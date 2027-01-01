#!/usr/bin/env python3
"""Four-controller hub, hotplug, queue and retirement tests with simulated I/O."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
USB = Path('kernel/src/drivers/usb/xhci')
HUB = USB/'usb_hub.c'
HOT = USB/'usb_hotplug.c'
HOST = Path('scripts/usb-multi-hub-host.c')
XHCI = USB/'xhci.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
# Submitted callbacks (including refusals), refusals, configured devices,
# and released configuration descriptor copies, for all four controllers.
CASES = {'isolation': (13, 0, 5, 5), 'queues': (535, 267, 1, 0), 'overlap': (11, 0, 6, 6),
         'root-probe': (4, 0, 38, 0), 'protocols': (3, 0, 2, 0),
         'boundary-events': (292, 0, 56, 0),
         'deadline': (6, 0, 3, 4), 'invalid': (8, 0, 0, 0),
         'tree': (7, 0, 4, 4), 'replacement': (8, 0, 2, 1),
         'retained': (10, 0, 2, 2), 'interrupted': (5, 0, 1, 1), 'reconnect': (8, 0, 1, 1)}
# All mutations must compile and reach their designated runtime assertions.
MUTATIONS = (
    ('short-root', HOT, 'return port && port <= xhci_driver', 'return port && port <= 16u && port <= xhci_driver',
     'root-probe', 'm->configurations == count'),
    ('high-ticket', HOT, '*port = cookie & UINT8_MAX;', '*port = cookie & 31u;',
     'queues', 'g_pending[0].words[0] == 1'),
    ('cookie', HOT, '(hc << 8)', '(hc & 0u)', 'isolation', 'hc == expected'),
    ('occupied-slot', HOT, '!(g_root_slots[hc] & hp_bit(slot)) && ', '',
     'reconnect', '!usb_hotplug_root_address(hc, 255, generation, 1)'),
    ('context', HUB, 'ctx->controller != hc || !ctx->parent_hub_slot', '!ctx->parent_hub_slot',
     'isolation', '!usb_hub_context_current(other'),
    ('detach', HUB, 'snapshot->controller != hc ||', '', 'isolation', '!detach_child(other'),
    ('publish', HUB, '|| !ctx || ctx->controller != hc ||', '|| !ctx ||',
     'isolation', '!publish_child(other'),
    ('close', HOT, '__atomic_fetch_or(&g_callbacks[hc], HP_CLOSED,',
     '__atomic_fetch_or(&g_callbacks[0], HP_CLOSED,', 'isolation', 'usb_hotplug_quiesce(2)'),
    ('drop', HOT, '__atomic_fetch_or(word, bit,', '__atomic_fetch_or(word, 0,',
     'queues', 'usb_hotplug_has_pending(0)'),
    ('retry', HOT, '#define HP_RETRY_LIMIT 3u', '#define HP_RETRY_LIMIT 2u',
     'queues', 'usb_hotplug_has_pending(3)'),
    ('timeout', HUB, 'if (!xhci_enumeration_allowed(hc)) break;\n        if (!usb_hotplug_root_current',
     'if (!usb_hotplug_root_current', 'deadline', 'mock[1].status_reads == 1'),
    ('forget', HOT, 'p->pending_ticket = 0; p->slot_id = 0;',
     'p->pending_ticket = 0; p->slot_id = 0; p->retired_slot = detached;',
     'tree', 'g_port_ctx[hc][1].retired_slot == 1'),
    ('skip-grandchild', HUB, 'next < tree->count;', 'next < 1;',
     'tree', 'm->disconnected == 4'),
    ('fresh-owner', HUB, 'tree->slots[i], tree->generation[i]',
     'tree->slots[i], xhci_driver[hc].slot_lifecycle[tree->slots[i]]',
     'tree', 'm->attempts == 4 && m->disables == 3'),
    ('skip-empty', HOT, 'hp_mask_t snapshot = g_retirement_mask[hc];', 'hp_mask_t snapshot = {0};',
     'tree', 'm->attempts == 4 && m->disables == 3'),
    ('skip-change', HUB, 'had_device && (!connected || change)', 'had_device && !connected',
     'replacement', 'm->disables == 1 && m->disconnected == 1'),
    ('skip-csc', HOT, '(portsc & (1u << 17))', '(portsc & (1u << 18))',
     'replacement', 'm->disconnected == 3 && m->disables == 1'),
    ('wrong-success', HOT, 'p->retirement_failed = !ok;', 'p->retirement_failed = false;',
     'retained', 'readiness(hc).failed'),
    ('ignore-failure', HOT, 'p->retirement_busy || p->retirement_failed',
     'p->retirement_busy || false', 'retained', 'm->attempts == !hc && !m->disables'),
    ('ignore-busy', HOT, 'p->retirement_busy || p->retirement_failed',
     'p->retirement_failed', 'reconnect', '!mock[hc].attempts && regs[hc][0].PortSC == 3'),
    ('descriptor', HUB, 'if (conf_buf) kfree(conf_buf);', '', 'isolation', '!m->config'),
)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    files = [HOST, HUB, HOT, XHCI, USB/'usb_ownership.c', Path('scripts/test-usb-multi-hub.py')]
    files += sorted(p.relative_to(ROOT) for base in ('kernel', 'shared') for p in (ROOT/base).rglob('*.h'))

    def inventory():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in files}

    def execute(label, cmd, expected=None):
        cmd = [str(value) for value in cmd]
        r = subprocess.run(cmd, cwd=ROOT, env=env, timeout=30, capture_output=True)
        (output/(label+'.json')).write_text(json.dumps(dict(argv=cmd, exit=r.returncode))+'\n')
        (output/(label+'.out')).write_bytes(r.stdout)
        (output/(label+'.err')).write_bytes(r.stderr)
        if expected is None:
            ok = not r.returncode and not r.stderr
        else:
            ok = (r.returncode == -signal.SIGABRT and expected.encode() in r.stderr and
                  b'Assertion' in r.stderr and not r.stdout)
        if not ok:
            raise ValueError((label, expected, r.returncode, r.stderr[-1000:]))
        return r.stdout.decode('ascii')

    initial = inventory()
    (output/'sources.json').write_text(json.dumps(initial, indent=2)+'\n')
    # Keep the driver's real protocol parser, limit report and probe order.
    # Only the register view and the actual device handshake are simulated.
    source = (ROOT/XHCI).read_text()
    probe = output/'probe.actual.c'
    bodies = []
    for signature in ('bool xhci_classify_root_ports', 'bool xhci_probe_ports',
                      'void xhci_root_status_event'):
        start = source.index('static '+signature+'(')
        bodies.append(source[start:source.index('\n}', start)+2])
    probe.write_text('\n'.join(bodies)+'\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
             '-fno-pie', '-no-pie', '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0',
             '-DHOBBYOS_SELFTEST=1', '-iquote', USB, f'-DPROBE_UNIT="{probe}"']
    records = {}
    for mode, options in MODES.items():
        binary = output/mode
        execute(mode+'-build', [*flags, *options, HOST, USB/'usb_ownership.c', '-o', binary])
        records[mode] = {}
        for name, (issued, refused, configs, copies) in CASES.items():
            text = execute(mode+'-'+name, [binary, name])
            if text != (f'MULTI_USB case={name} hc=4 issued={issued} refused={refused} '
                        f'configs={configs} copies_freed={copies} PASS\n'):
                raise ValueError((mode, name, text))
            records[mode][name] = text.strip()

    rejected = {}
    for name, source, before, after, case, reason in MUTATIONS:
        body = (ROOT/source).read_text()
        if body.count(before) != 1:
            raise ValueError(('mutation source', name))
        mutant = output/(name+'.c')
        mutant.write_text(body.replace(before, after))
        macro = 'HOTPLUG_UNIT' if source == HOT else 'HUB_UNIT'
        binary = output/('fault-'+name)
        execute('fault-'+name+'-build', [*flags, f'-D{macro}="{mutant}"', HOST, USB/'usb_ownership.c', '-o', binary])
        execute('fault-'+name, [binary, case], reason)
        rejected[name] = dict(source=str(source), case=case, assertion=reason)
    if inventory() != initial:
        raise ValueError('inputs changed during execution')
    result = dict(status='PASS', controllers=4, guest_boots=0, actual_executions=len(MODES)*len(CASES),
                  builds=records, refused_mutations=rejected,
                  authority='Actual root probe, hub, hotplug and root ownership. Hardware, clock and queue delivery substituted.')
    (output/'results.json').write_text(json.dumps(result, indent=2)+'\n')
    print(f'USB multi-hub PASS {len(CASES)} cases x {len(MODES)} builds, {len(rejected)} refused mutations')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path, help='new directory for binaries and logs')
    run(parser.parse_args().output)
