#!/usr/bin/env python3
"""Check interruptible modal waits, redraws and sampling in the kernel C sources."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ROUTER = Path('kernel/src/core/input_router.c')
TASKMAN = Path('kernel/src/shell/commands/cmd_taskman.c')
UNITS = ['scripts/taskman-deadline-host.c', 'kernel/src/core/spinlock.c',
         'kernel/src/core/preempt.c', 'kernel/src/drivers/usb/xhci/usb_ownership.c',
         'kernel/src/core/rcu.c']
DISPLAY = ['scripts/taskman-redraw-host.c', 'kernel/src/core/task_metrics.c',
           'kernel/src/core/task_format.c', 'kernel/src/libc/string.c',
           'kernel/src/shell/commands/taskman_view.c']
MODES = {'normal': [], 'asan': ['-fsanitize=address', '-fno-omit-frame-pointer'],
         'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all']}
MUTATIONS = (
    ('lost-key', ROUTER, 'if (q->count) {', 'if (!route && q->count) {', 'atomic-empty'),
    ('overlap', ROUTER, 'g_modal_alarm.active == (uintptr_t)context',
     'g_modal_alarm.active && context', 'old-callback'),
    ('rearm', ROUTER, 'bool arm = !g_modal_alarm.active',
     'bool arm = route || !g_modal_alarm.active', 'rearm-on-navigation'),
    ('leak', ROUTER, 'if (handle.id) (void)timers_cancel(handle);',
     'if (!handle.id) (void)timers_cancel(handle);', 'timer-residue'),
    # Match the modal wait guard alone. Serial Escape has a separate route check.
    ('route', ROUTER,
     'if (g_router.state != INPUT_ROUTE_MODAL || g_router.generation != route)',
     'if (g_router.state != INPUT_ROUTE_MODAL || g_router.generation == route)',
     'reject-identity'),
    ('drift', TASKMAN, '(now - *next) % period', '0', 'lagged-sample'),
    ('coalesce', TASKMAN, 'if (action != TASKMAN_ACTION_NONE) return action;',
     'if (action == TASKMAN_ACTION_EXIT) return action;', 'first-visible'),
)
PASS = b'PASS events=111 prepares=109 commits=108 signals=104 timeouts=2 arms=11 frees=11\n'
DISPLAY_PASS = (b'PASS frames=126 incremental=109 failures=2 saved_rows=11566 '
                b'cells_per_frame=31375 pixels_per_frame=251000\n')
DISPLAY_MUTATIONS = (
    ('old-row', 'index != c->painted_selection && ', '', '!memcmp(screen[0].pixels'),
    ('new-row', ' && index != c->nav.selected_index)', ')', '!memcmp(screen[0].pixels'),
    ('page', 'c->painted_first == c->nav.first_visible &&', '', '!memcmp(screen[0].pixels'),
    ('resize', 'region_equal(&c->previous_region, &r) &&', '', '!memcmp(screen[0].pixels'),
    ('scroll', 'c->scroll_before == console_scroll_count() &&', '', '!memcmp(screen[0].pixels'),
    ('failed', 'c->painted = false;', '', '!render(ui,false) && !ui->painted'),
    ('row-io', 'c->present_calls++;', 'c->present_calls+=2;', 'visited[side]==ui->present_calls'),
    ('resample', '!sample && c->painted;', 'c->painted;', 'visited[1]==height'),
)


def run(folder):
    folder.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
             '-no-pie', '-fno-pie', '-ffunction-sections', '-fdata-sections',
             '-DHOBBYOS_PREEMPT_HOST_TEST=1', '-iquote', str(ROUTER.parent),
             '-iquote', str(TASKMAN.parent), '-Wl,--gc-sections']
    display_flags = [*flags, '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0', '-fno-builtin']
    deps = subprocess.check_output([*flags, '-MM', '-MT', 'unit', *UNITS], cwd=ROOT, env=env, text=True)
    deps += subprocess.check_output([*display_flags, '-MM', '-MT', 'unit', *DISPLAY],
                                    cwd=ROOT, env=env, text=True)
    files = {(ROOT/p).resolve().relative_to(ROOT) for p in deps.split() if p not in ('unit:', '\\')}
    files.add(Path(__file__).resolve().relative_to(ROOT))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(files)}

    def invoke(label, args, stdout=b'', refusal='', assertion=''):
        args = list(map(str, args))
        result = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=args, exit=result.returncode))+'\n')
        (folder/(label+'.out')).write_bytes(result.stdout)
        (folder/(label+'.err')).write_bytes(result.stderr)
        expected = ('TIMER_ASSERT '+refusal+'\n').encode() if refusal else b''
        rejected = (b'Assertion' in result.stderr and assertion.encode() in result.stderr
                    if assertion else result.stderr == expected)
        if (result.returncode != (-signal.SIGABRT if refusal or assertion else 0) or
                result.stdout != stdout or not rejected):
            raise RuntimeError((label, result.returncode, result.stdout[:200], result.stderr[-600:]))

    start = hashes()
    (folder/'sources.json').write_text(json.dumps(start, indent=2)+'\n')
    for mode, opts in MODES.items():
        invoke(mode+'-build', [*flags, *opts, *UNITS, '-o', folder/mode])
        invoke(mode, [folder/mode], stdout=PASS)
        label = 'display-'+mode
        invoke(label+'-build', [*display_flags, *opts, *DISPLAY, '-o', folder/label])
        invoke(label, [folder/label], stdout=DISPLAY_PASS)
    for label, path, before, after, reason in MUTATIONS:
        original = (ROOT/path).read_text()
        if original.count(before) != 1:
            raise RuntimeError('changed control '+label)
        altered = folder/(label+'.c')
        altered.write_text(original.replace(before, after))
        unit = 'ROUTER_UNIT' if path == ROUTER else 'TASKMAN_UNIT'
        invoke(label+'-build', [*flags, f'-D{unit}="{altered}"', *UNITS, '-o', folder/label])
        invoke(label, [folder/label], refusal=reason)
    original = (ROOT/TASKMAN).read_text()
    for label, before, after, reason in DISPLAY_MUTATIONS:
        if original.count(before) != 1:
            raise RuntimeError('changed control '+label)
        altered = folder/(label+'.c')
        altered.write_text(original.replace(before,after))
        invoke(label+'-build', [*display_flags, f'-DTASKMAN_SOURCE="{altered}"',
                                *DISPLAY, '-o', folder/label])
        invoke(label, [folder/label], assertion=reason)
    if start != hashes():
        raise RuntimeError('changed inputs')
    print(f'TASKMAN_DEADLINE PASS profiles={len(MODES)} fixtures=2 '
          f'refused={len(MUTATIONS)+len(DISPLAY_MUTATIONS)}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    os.umask(0o077)
    run(parser.parse_args().output.resolve())
