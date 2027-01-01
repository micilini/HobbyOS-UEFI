#!/usr/bin/env python3
"""Check shell editing/history and live Taskman navigation in hosted kernel C."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = Path('scripts/key-navigation-host.c')
SHELL = Path('kernel/src/shell/shell.c')
TASKMAN = Path('kernel/src/shell/commands/cmd_taskman.c')
UNITS = (Path('kernel/src/graphics/console.c'), Path('kernel/src/shell/commands/taskman_view.c'),
         Path('kernel/src/core/task_format.c'))
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
# Special events, repeats, pre/post-edit lines checked including pixels,
# real reconciliations against the task list, and inert shell dispatches.
CASES = {'edit': (9, 4, 6, 0, 0), 'history': (21, 9, 18, 0, 42),
         'wrap': (9, 0, 7, 0, 2), 'modes': (9, 5, 2, 0, 1),
         'taskman-pages': (48, 27, 0, 57, 0), 'taskman-modes': (10, 5, 0, 2, 0)}
MUTATIONS = (
    ('home', SHELL, 'KEY_SPECIAL_HOME:  shell_move_to(0)', 'KEY_SPECIAL_HOME:  shell_move_to(g_len)',
     'edit', 'g_pos == pos'),
    ('end', SHELL, 'KEY_SPECIAL_END:   shell_move_to(g_len)', 'KEY_SPECIAL_END:   shell_move_to(0)',
     'edit', 'g_pos == pos'),
    ('one-line', SHELL, '#define SHELL_HISTORY_PAGE 8', '#define SHELL_HISTORY_PAGE 1',
     'history', 'g_len == (int)strlen(text)'),
    ('lose-draft-position', SHELL, 'g_hist_draft, g_hist_draft_len, g_hist_draft_pos',
     'g_hist_draft, g_hist_draft_len, g_hist_draft_len', 'history', 'g_pos == pos'),
    ('wrong-screen-row', SHELL, 'cell / cols', 'cell / cols + 1', 'wrap', 'start_cell + pos'),
    ('pause-leak', SHELL, 'if (g_shell_active && !shell_modal_pause_load()) {\n        shell_status_clear_locked',
     'if (g_shell_active) {\n        shell_status_clear_locked', 'modes', 'g_hist_nav == 0 && g_pos == 3'),
    ('task-page-down', TASKMAN, 'target + rows : n - 1', 'target + 1 : n - 1',
     'taskman-pages', 'action == (page ?'),
    ('lose-id', TASKMAN, 'if (target != old) {', 'v->selected_id = 0;\n    if (target != old) {',
     'taskman-pages', 'taskman.nav.selected_id == before.selected_id'),
    ('repeat', TASKMAN, 'e.type != INPUT_EVENT_SPECIAL || !n || !rows',
     'e.repeated || e.type != INPUT_EVENT_SPECIAL || !n || !rows', 'taskman-pages', 'action == (page ?'),
    ('hidden-list', TASKMAN, 'if (e.type != INPUT_EVENT_SPECIAL || !n || !rows)',
     'if (!rows) rows = 1;\n    if (e.type != INPUT_EVENT_SPECIAL || !n)', 'taskman-modes',
     'taskman.ignored == 8'),
)
CONTROLS = (
    ('exit-key', 'HOBBYOS_TASKMAN_NEGATIVE_EXIT_ANY_KEY', 'taskman-modes', 'taskman.ignored == 6'),
    ('page-clamp', 'HOBBYOS_TASKMAN_NEGATIVE_NO_PAGE_CLAMP', 'taskman-pages', 'v->selected_index == index'),
)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    sources = [Path('scripts/test-key-navigation.py'), HOST, SHELL, TASKMAN, *UNITS]
    sources += sorted(p.relative_to(ROOT) for base in ('kernel', 'shared') for p in (ROOT/base).rglob('*.h'))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sources}

    def execute(label, arguments, expected_failure=None):
        arguments = [str(a) for a in arguments]
        r = subprocess.run(arguments, cwd=ROOT, capture_output=True, env=env, timeout=30)
        (output/(label+'.json')).write_text(json.dumps(dict(argv=arguments, exit=r.returncode))+'\n')
        (output/(label+'.out')).write_bytes(r.stdout)
        (output/(label+'.err')).write_bytes(r.stderr)
        if expected_failure is None:
            ok = not r.returncode and not r.stderr
        else:
            ok = (r.returncode == -signal.SIGABRT and b'Assertion' in r.stderr and
                  expected_failure.encode() in r.stderr and not r.stdout)
        if not ok:
            raise ValueError((label, r.returncode, expected_failure, r.stderr[-800:]))
        return r.stdout.decode('ascii')

    initial = hashes()
    (output/'sources.json').write_text(json.dumps(initial, indent=2)+'\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
             '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0',
             '-iquote', SHELL.parent, '-iquote', TASKMAN.parent]
    records = {}
    objects = []
    for mode, options in MODES.items():
        binary = output/mode
        if mode == 'normal':
            for unit in UNITS:
                obj = output/(unit.stem+'.o')
                execute(unit.stem+'-build', [*flags, '-c', unit, '-o', obj])
                objects.append(obj)
        execute(mode+'-build', [*flags, *options, HOST, *(objects if mode == 'normal' else UNITS), '-o', binary])
        records[mode] = {}
        for case, (keys, repeats, lines, frames, commands) in CASES.items():
            for source in ('usb', 'ps2'):
                label = f'{case}-{source}'
                text = execute(mode+'-'+label, [binary, case, source])
                if text != (f'NAV case={case} source={source} keys={keys} repeats={repeats} '
                            f'lines={lines} frames={frames} commands={commands} PASS\n'):
                    raise ValueError((mode, label, text))
                records[mode][label] = text.strip()

    refused = {}

    def negative(name, option, case, reason):
        label = 'fault-'+name
        binary = output/label
        execute(label+'-build', [*flags, option, HOST, *objects, '-o', binary])
        execute(label, [binary, case, 'usb'], reason)
        refused[name] = dict(case=case, assertion=reason)

    for name, unit, before, after, case, reason in MUTATIONS:
        body = (ROOT/unit).read_text()
        if body.count(before) != 1:
            raise ValueError(('mutation source', name))
        changed = output/(name+'.c')
        changed.write_text(body.replace(before, after))
        macro = 'SHELL_SOURCE' if unit == SHELL else 'TASKMAN_SOURCE'
        negative(name, f'-D{macro}="{changed}"', case, reason)
    for name, define, case, reason in CONTROLS:
        negative(name, f'-D{define}=1', case, reason)
    if initial != hashes():
        raise ValueError('source changed during execution')
    result = dict(status='PASS', guest_boots=0, actual_executions=sum(map(len, records.values())),
                  builds=records, refused_mutations=refused,
                  authority='Actual shell, console, Taskman input, layout and reconciliation. '
                            'Routed events, dispatch handlers, modal queue and pixel sink substituted.')
    (output/'results.json').write_text(json.dumps(result, indent=2)+'\n')
    print(f'Navigation PASS {result["actual_executions"]} actual C executions, {len(refused)} refused controls')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new output directory')
    run(parser.parse_args().output)
