#!/usr/bin/env python3
"""Exercise real hub polling, xHCI control retention and DMA with hosted I/O."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
USB = Path('kernel/src/drivers/usb/xhci')
HUB = USB / 'usb_hub.c'
XHCI = USB / 'xhci.c'
EP0 = USB / 'usb_ownership.c'
DMA = Path('kernel/src/memory/dma_buffer.c')
HOST = Path('scripts/usb-hub-control-host.c')
UNITS = (EP0, USB / 'xhci_dma.c', DMA, DMA.parent / 'mapping_core.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}

# Completion code (zero withholds delivery), setup/data/status TRB,
# scenario from the C fixture, accepted keyboard reports, expected scopes.
CASES = {
    'healthy': (1, 2, 0, 2, []),
    'disconnect': (1, 2, 1, 0, []),
    'no-memory': (1, 2, 2, 2, []),
    'cc4-setup': (4, 0, 0, 4, ['slot']),
    'cc4-data': (4, 1, 0, 4, ['slot']),
    'cc4-status': (4, 2, 0, 4, ['slot']),
    'timeout': (0, 1, 0, 2, []),
    'cc6': (6, 1, 0, 2, []),
    'failed-disable': (4, 1, 3, 3, ['slot']),
    'no-erdp': (4, 1, 4, 2, []),
    'second-port': (4, 1, 5, 4, ['slot']),
    'other-request': (4, 1, 6, 2, []),
    'repeat-slot': (4, 1, 7, 5, ['slot', 'controller']),
    'short-data': (1, 2, 8, 2, []),
    'disable-race': (4, 1, 9, 2, ['controller']),
    'wrap-data': (4, 1, 10, 4, ['slot']),
    'wrap-status': (4, 2, 11, 4, ['slot']),
}

# Every variant must link, run, and stop at the intended C assertion.
MUTATIONS = (
    ('drop-hub', HUB, 'if (!usb_hub_get_port_status(hc, hub_snap.slot_id, port, &status))\n                break;',
     'if (!usb_hub_get_port_status(hc, hub_snap.slot_id, port, &status)) {\n'
     '                invalidate_hub(hc, hub_snap.slot_id, &hub_snap); break; }',
     'no-memory', 's.buffers == 102 && usb_hub_get_count(0) == 3'),
    ('skip-disconnect', HUB, 'if (had_device && (!connected || change))', 'if (had_device && change)',
     'disconnect', '!keyboard1 && !keyboard2'),
    ('short-as-success', XHCI, 'if (retired) return !short_data;', '(void)short_data; if (retired) return true;',
     'short-data', 'keyboard1 && keyboard2 && delivered == 2 && !departures && !n_disabled'),
    ('early-erdp', EP0, 'cc == 4 && o->count == 3) o->phase = USB_EP0_OBSERVED;',
     'cc == 4 && o->count == 3) o->phase = USB_EP0_REJECTED;', 'no-erdp', 'o->phase == USB_EP0_OBSERVED'),
    ('wrong-code', EP0, 'o->hub_status && cc == 4', 'o->hub_status && cc != 1',
     'cc6', 'failure ? USB_EP0_QUARANTINED'),
    ('old-life', EP0, 'lifecycle != o->lifecycle || event_data', '!lifecycle || event_data',
     'healthy', 'o->lifecycle + 1'),
    ('wrong-slot', EP0, 'slot != o->slot || endpoint', '!slot || endpoint',
     'healthy', 'slot == 1 ? 2 : 1'),
    ('short-not-recorded', EP0, 'o->short_data = true;', 'o->short_data = false;',
     'short-data', 'o->short_data'),
    ('wrong-stage', EP0, 'o->matched_stage = i;', 'o->matched_stage = 0;',
     'wrap-status', 'o->matched_stage == stage'),
    ('stale-cycle', XHCI, 'slot_ep0_cycle[slot_id] ^= 1;', 'slot_ep0_cycle[slot_id] ^= 0;',
     'wrap-data', '(data->Control & 1) == (scenario == WRAP_STATUS)'),
    ('missing-isp', XHCI, 'uint32_t isp = hub_status ? (1u << 2) : 0u;', 'uint32_t isp = 0u;',
     'short-data', 'data->Control & (1u << 2)'),
    ('unblock-too-early', XHCI, '|| slot_pages[hc][slot_id].control_blocked;', ';',
     'cc4-data', 'previous == g_ep0_owner[0].generation'),
    ('keep-polling', HUB, 'if (xhci_control_blocked(hc, hub_snap.slot_id))', 'if (false)',
     'cc4-data', 'allocation_attempts - attempts_before == 8'),
    ('poll-quarantined', XHCI, 'bool blocked = slot_pages[hc][slot_id].control_blocked ||',
     'bool blocked = slot_pages[hc][slot_id].control_blocked &&', 'timeout',
     'allocation_attempts == attempts_before'),
    ('lost-handoff', XHCI, 'if (handoff) owner->phase = USB_EP0_IDLE;',
     'if (handoff) owner->phase = USB_EP0_QUARANTINED;', 'cc4-data', 'g_ep0_owner[0].phase == USB_EP0_IDLE'),
    ('keep-blocked', XHCI, 'slot_pages[hc][slot_id].control_blocked = false;',
     'slot_pages[hc][slot_id].control_blocked = true;', 'cc4-status', '!slot_pages[0][13].control_blocked'),
    ('second-page', XHCI, '&& !pages->retained_control.generation;', ';',
     'repeat-slot', '!s.accepting && s.isolated && s.uncertain == 2'),
    ('skip-isolation', XHCI, '(void)xhci_isolate_retained_status(hc, buffer);', '(void)buffer;',
     'disable-race', '!s.accepting && s.isolated && s.uncertain == 1'),
    ('early-release', DMA, 'else if (ok) slot->state = DMA_UNCERTAIN;', 'else if (ok) slot->state = DMA_COMPLETED;',
     'cc4-setup', 's.accepting && !s.isolated && s.uncertain == 1'),
    ('missing-stop', DMA, 'bool safe = stopped && drained && !s->users;',
     'bool safe = (stopped || drained) && !s->users;', 'cc4-data', 'false, true) && released == before'),
)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(output), ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    snapshot = output / 'source'
    files = {HOST, HUB, XHCI, Path('scripts/test-usb-hub-control.py'), *UNITS}
    for base in ('kernel', 'shared'):
        files.update(p.relative_to(ROOT) for p in (ROOT / base).rglob('*.h'))

    def inventory(base):
        return {str(p): digest((base / p).read_bytes()) for p in sorted(files)}

    def save(name, obj):
        (output / (name + '.json')).write_text(json.dumps(obj, indent=2, sort_keys=True) + '\n')

    def execute(label, argv, witness=None):
        args = list(map(str, argv))
        try:
            r = subprocess.run(args, cwd=snapshot, env=env, timeout=60, capture_output=True)
            code, stdout, stderr = r.returncode, r.stdout, r.stderr
        except subprocess.TimeoutExpired as exc:
            code, stdout, stderr = 'timeout', exc.stdout or b'', exc.stderr or b''
        (output / (label + '.out')).write_bytes(stdout)
        (output / (label + '.err')).write_bytes(stderr)
        save(label, dict(argv=args, exit=code, witness=witness, stdout=digest(stdout), stderr=digest(stderr)))
        if witness is None:
            ok = code == 0 and not stderr
        else:
            ok = (code == -signal.SIGABRT and re.fullmatch(rb'hub-control:\d+: [^\n]+\n', stderr)
                  and witness.encode() in stderr and b'HOST_ASSERTIONS PASS' not in stdout)
        if not ok:
            raise ValueError((label, code, stdout[-300:], stderr[-900:]))
        return stdout.decode('ascii')

    initial = inventory(ROOT)
    for name in files:
        dest = snapshot / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / name, dest)
    if inventory(snapshot) != initial:
        raise ValueError('snapshot differs')
    save('sources', initial)

    def build(label, options, change=None):
        unit = output / label
        unit.mkdir()
        inputs = list(UNITS)
        control = (snapshot / XHCI).read_text()
        if change:
            source, before, after = change
            body = (snapshot / source).read_text()
            if body.count(before) != 1:
                raise ValueError((label, 'ambiguous mutation', before))
            mutant = unit / source.name
            mutant.write_text(body.replace(before, after))
            if source == XHCI:
                control = mutant.read_text()
            elif source in inputs:
                inputs[inputs.index(source)] = mutant
        # Keep the exact retirement code, including its event fence and slot
        # lifetime checks. Only the hardware command response is simulated.
        start = control.index('static bool xhci_disable_slot_owned(')
        stop = control.index('static void __attribute__((unused)) xhci_drain_events', start)
        (unit / 'slot.actual.inc').write_text(control[start:stop])
        binary = unit / 'runner'
        flags = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fno-builtin', '-fno-pie', '-no-pie',
                 '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-I.', '-iquote', unit,
                 '-iquote', USB, '-iquote', DMA.parent]
        execute(label + '-build', [*flags, *options, HOST, *inputs, '-o', binary])
        return binary

    builds = {}
    for mode, options in MODES.items():
        binary = build(mode, ['-O2', '-g', *options])
        builds[mode] = {}
        for case, (cc, stage, scenario, delivered, scopes) in CASES.items():
            text = execute(mode + '-' + case, [binary, cc, stage, scenario])
            wire = [line for line in text.splitlines() if '[USB_CONTROL]' in line]
            phase = ('setup', 'data', 'status')[stage]
            index = {'second-port': 3, 'wrap-data': 254, 'wrap-status': 253}.get(case, 0)
            expected = [f'[USB_CONTROL] hc=0 slot=13 request=port_status cc=4 scope={scope} storage=retained '
                        f'life={1 + 2 * num} port={2 if case == "second-port" else 1} stage={phase} '
                        f'setup_index={index + 3 * num} cycle=1 event_length=0'
                        for num, scope in enumerate(scopes)]
            observation = (f'OBSERVED code={cc} trb={stage} scenario={scenario} delivered={delivered} '
                           r'waits=\d+ events=\d+')
            if (wire != expected or 'unreachable, invalidating' in text
                    or not re.fullmatch(observation, text.splitlines()[-2])
                    or not re.fullmatch(r'HOST_ASSERTIONS PASS stopped_drained_model=1 released=\d+',
                                        text.splitlines()[-1])):
                raise ValueError((mode, case, text))
            builds[mode][case] = digest(text.encode())
        if builds[mode] != builds['normal']:
            raise ValueError((mode, 'non-identical traces'))

    rejected = {}
    for name, source, before, after, case, witness in MUTATIONS:
        label = 'fault-' + name
        binary = build(label, ['-O0'], (source, before, after))
        execute(label, [binary, *CASES[case][:3]], witness)
        rejected[name] = dict(source=str(source), case=case, assertion=witness)
    if inventory(ROOT) != initial or inventory(snapshot) != initial:
        raise ValueError('source changed during execution')
    summary = dict(status='PASS', actual_executions=len(CASES) * len(MODES), builds=builds,
                   refused_mutations=rejected, guest_boots=0,
                   authority='Hosted hub polling, EP0, DMA, input transport and slot retirement. '
                             'Hardware, time, interrupt delivery and keyboard consumer simulated.')
    save('summary', summary)
    print(f'USB hub control PASS {len(CASES)} cases x {len(MODES)} builds, {len(rejected)} refused mutations')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new directory for binaries and logs')
    run(parser.parse_args().output)
