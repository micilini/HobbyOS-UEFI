#!/usr/bin/env python3
"""Validate controller DMA admission, quarantine and retirement using real C."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DMA = 'kernel/src/memory/dma_buffer.c'
XHCI = 'kernel/src/drivers/usb/xhci'
COMMON = [DMA, 'kernel/src/memory/mapping_core.c', XHCI + '/xhci_dma.c']
SESSION = ['-pthread', '-DHOBBYOS_SELFTEST=1', 'scripts/dma-session-host.c']
LEGACY = {
    'device-dma': ['-DHOBBYOS_DEBUG_ASSERT=0', 'scripts/device-dma-host.c', 'kernel/src/utils/bitmap.c'],
    'usb-control': ['-pthread', 'scripts/usb-control-host.c', XHCI + '/usb_ownership.c'],
}
CASES = {'independent': 4, 'lifecycle': 3, 'timeout': 2, 'reuse': 2, 'cross': 2, 'unknown': 1, 'failures': 2,
         'capacity': 2048, 'acquiring': 2, 'releasing': 2, 'exclusive': 1, 'rejected-status': 3}
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
# Each private mutation must compile and fail at the exact intended assertion.
MUTANTS = {
    'retained-size': ('slot->buffer.backing_bytes == buffer->backing_bytes', 'true',
                      'rejected-status', '!xhci_retain_port_status(0, &bad)'),
    'retained-visible': ('else if (ok) slot->state = DMA_UNCERTAIN;',
                         'else if (ok) slot->state = DMA_COMPLETED;',
                         'rejected-status', '!xhci_transfer_release(0, data)'),
    'retained-isolation': ('if (ok && escalate) {', 'if (ok && !escalate) {',
                           'rejected-status', 'state.accepting && !state.isolated && state.uncertain == 1 && !state.in_flight'),
    'identity': ('a.id == b.id', 'a.id', 'lifecycle',
                 '!xhci_dma_session_close(0, DEV+1, GEN) && !xhci_dma_session_close(0, DEV, GEN+1)'),
    'reopen': ('owner.generation > s->owner.generation', 'owner.generation >= s->owner.generation',
               'reuse', '!xhci_dma_session_open(0, DEV, GEN, 1) && !xhci_dma_session_open(0, DEV, GEN-1, 1)'),
    'late-event': ('slot->buffer.handle.generation == handle.generation', 'true', 'reuse',
                   'result.accepting && !result.isolated && result.in_flight == 1 && releases == 1'),
    'foreign': ('slot->session == s &&', '(!s || slot->session == s) &&', 'cross',
                '!dma_buffer_lookup(owned.cpu, 64, &copy, &address)'),
    'displaced': ('matches(slot->owner, s->owner)', 'true', 'unknown',
                  '!dma_session_retire(&s, displaced, true, true) && !releases'),
    'in-flight': ('slot->state != DMA_IN_FLIGHT', 'slot->state <= DMA_UNCERTAIN',
                  'lifecycle', '!xhci_dma_session_retire(0, DEV, GEN, true, true) && !releases'),
    'stop': ('stopped && drained && !s->users', '(stopped || drained) && drained && !s->users',
             'lifecycle', '!xhci_dma_session_retire(0, DEV, GEN, false, true) && !releases'),
    'drain': ('stopped && drained && !s->users', 'stopped && (stopped || drained) && !s->users',
              'lifecycle', '!xhci_dma_session_retire(0, DEV, GEN, true, false) && !releases'),
    'publish': ('if (ok && s && !s->accepting)', 'if (ok && s && s->retired)', 'acquiring',
                '!xhci_transfer_allocate(0, 64)'),
}


def check_legacy(label, raw):
    if label == 'device-dma':
        if raw != ('DEVICE_DMA_HOST checks=532970 logical_frames=268435456 '
                   'privileged_operations=SUBSTITUTED status=PASS\n'):
            raise ValueError((label, raw))
    else:
        match = re.fullmatch(r'USB_CONTROL_HOST checks=(\d+) terminal_events=302 concurrent_callers=2 '
                             r'contention_observed=1 wraps=2 retained_timeout=1 cpu_bus_separate=1 status=PASS\n',
                             raw)
        if not match or int(match[1]) < 6355:
            raise ValueError((label, raw))


def run(out, legacy):
    out = out.resolve()
    out.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out), ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    snapshot = out / 'sources'

    def save(label, obj):
        (out / (label + '.json')).write_text(json.dumps(obj, indent=2) + '\n')

    def execute(label, args, *, witness=None, base=snapshot):
        argv = list(map(str, args))
        try:
            r = subprocess.run(argv, cwd=base, env=env, capture_output=True, timeout=60)
            code, stdout, stderr = r.returncode, r.stdout, r.stderr
        except subprocess.TimeoutExpired as error:
            code, stdout, stderr = 'TIMEOUT', error.stdout or b'', error.stderr or b''
        (out / (label + '.out')).write_bytes(stdout)
        (out / (label + '.err')).write_bytes(stderr)
        save(label, dict(argv=argv, exit=code, witness=witness))
        expected = f'failed: {witness}\n'.encode('ascii') if witness else b''
        if code != (97 if witness else 0) or stderr != expected or (witness and stdout):
            raise ValueError((label, code, stdout[-300:], stderr[-900:]))
        return stdout.decode('ascii')

    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
             '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections']
    groups = {'session': SESSION}
    if legacy:
        groups.update(LEGACY)
    files = {'scripts/test-dma-session.py'}
    for subject, inputs in groups.items():
        deps = execute(subject+'-deps', [*flags, '-MM', *inputs, *COMMON], base=ROOT)
        for name in deps.replace('\\\n', ' ').split():
            if not name.endswith(':'):
                files.add(str((ROOT/name).resolve().relative_to(ROOT)))
    for name in sorted(files):
        (snapshot/name).parent.mkdir(parents=True, exist_ok=True)
        (snapshot/name).write_bytes((ROOT/name).read_bytes())

    def hashes(base):
        return {p: hashlib.sha256((base / p).read_bytes()).hexdigest() for p in sorted(files)}

    initial = hashes(snapshot)
    save('sources', initial)
    for mode, options in MODES.items():
        for subject, inputs in groups.items():
            prefix = subject + '-' + mode
            binary = out / prefix
            execute(prefix+'-build', [*flags, *options, *inputs, *COMMON, '-o', binary])
            if subject != 'session':
                check_legacy(subject, execute(prefix, [binary]))
                continue
            for case, runs in CASES.items():
                result = execute(prefix+'-'+case, [binary, case])
                if result != f'PASS {case} runs={runs}\n':
                    raise ValueError((mode, case, result))
    original = (snapshot/DMA).read_text()
    for fault, (before, after, case, witness) in MUTANTS.items():
        if original.count(before) != 1:
            raise ValueError('mutation does not select one expression: '+fault)
        prefix = 'mutant-'+fault
        binary, source = out/prefix, out/(prefix+'.c')
        source.write_text(original.replace(before, after))
        execute(prefix+'-build', [*flags, *SESSION, '-I', Path(DMA).parent, source,
                                  *COMMON[1:], '-o', binary])
        execute(prefix, [binary, case], witness=witness)
    if hashes(ROOT) != initial or hashes(snapshot) != initial:
        raise ValueError('source changed')
    result = dict(status='PASS', hosted=len(CASES)*len(MODES), modes=list(MODES),
                  cases=CASES, negative=list(MUTANTS), legacy=list(LEGACY) if legacy else [],
                  legacy_executions=len(LEGACY)*len(MODES) if legacy else 0,
                  authority='actual DMA/session and xHCI adapter, simulated PMM and stop/drain proofs')
    save('receipt', result)
    print(json.dumps(result))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--legacy', action='store_true', help='also run prior PMM and EP0 contracts')
    args = parser.parse_args()
    run(args.output, args.legacy)
