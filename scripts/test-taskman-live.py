#!/usr/bin/env python3
"""Read real TASKMAN frames, tasks and USB traffic from isolated production or SELFTEST q35/KVM guests."""
import argparse
from functools import lru_cache
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import struct
import subprocess
import sys
import time
import uuid
from PIL import Image

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE / 'test-diagnostic-paths.py'))
BOOT, POWER, KEYS = (BASE[name] for name in ('BOOT', 'POWER', 'KEYS'))
sha, save, check, read_json = (BASE[name] for name in ('sha', 'save', 'check', 'read_json'))
u32, u64 = KEYS['u32'], KEYS['u64']
KEYS['HID'].update(up=82, down=81)
KEYS['SPECIAL'].update(up=243, down=244)
SCRIPTS = (*BASE['SCRIPTS'], 'test-taskman-live.py')
NS = 1_000_000_000
REFRESH = 250
VISIBLE = 7
OLD = {
    'production': ('5f2810a8b74d691b4a59cd1b5f90eda0be219037be6945f497f5c28c3deed511',
                   'def4c22051ff1cd90eb88f6a398836de20ba9c4bdc55caed80e36b57da7c240f'),
    'laboratory': ('5470bd858ddb88482c5ee7f9ed78c081e78b61e386513de7799564f6d9603aaa',
                   '370453d5424d3072896a33faa3bc122307b871f4ed0d3b3c45522d7768c01a14'),
}
STATES = ['READY', 'RUNNING', 'BLOCKED', 'SLEEPING', 'ZOMBIE']
CLASSES = ['Interactive', 'Normal']
STEPS = ('open', 'down', 'up', 'pgdn', 'aged', 'end', 'pgup', 'home')
SNAP = ('id name lifecycle_generation state task_class flags on_cpu current_cpu_slot last_cpu_slot '
        'wait_kind wait_active wait_generation schedule_count runtime_ns_total')
LAYOUTS = {
    'scheduler_cpu_state_t': ('slot current idle handoff.active accounting.ready accounting.first_error '
        'accounting.interval.owner.id accounting.interval.owner.lifecycle_generation '
        'accounting.interval.active accounting.interval.slot accounting.interval.start_ns '
        'accounting.interval.task_base_ns'),
    'modal_ui_runtime_t': 'active_context',
    'modal_ui_context_t': 'canary_begin name user_ctx context_state entry_started entry_completed',
    'taskman_ui_context_t': ('refresh_ms layout.mode layout.region_x layout.region_y layout.region_width '
        'layout.region_height layout.visible_task_rows model.tasks model.count model.total model.sample_time_ns '
        'model.registry_generation model.truncated model.allocation_failed nav.page_index nav.page_count '
        'nav.selected_index nav.selected_id nav.first_visible nav.last_visible nav.page_changes nav.selection_changes '
        'full_frames fallback_frames last_full_frame_ns inputs ignored render_failures'),
    'task_snapshot_t': SNAP + ' is_current',
    'task_t': SNAP + ' registry_list registry_registered affinity.restricted affinity.allowed.words[0]',
    'taskman_stats_t': ('sessions frames inputs ignored_inputs render_failures full_frames fallback_frames '
        'selection_changes page_changes last_session_scroll_delta last_session_full_frames '
        'last_session_clipped_writes row_overflows page_range_violations selection_range_violations '
        'duplicate_row_ids hidden_truncations stale_cells visual_workspace_live last_selected_id'),
}


def layout_source(old):
    fields = LAYOUTS.copy()
    if not old:
        fields['task_t'] += (' last_run_end_ns last_run_slot wait_object_key wake_reason '
                             'queue_membership list.next list.prev')
        fields['input_queue_t'] = 'waiters.head'
        fields['task_snapshot_t'] += (' last_run_end_ns last_run_slot allowed_count first_allowed_cpu '
                                      'affinity_restricted transition wake_intent.stage is_idle')
        fields['taskman_ui_context_t'] += (' nav.selected_generation nav.selection_changed '
                                           'model.capture_changed model.capture_stale '
                                           'route_generation next_sample_ms')
    text = ['#include <stdio.h>', '#include <stddef.h>', '#include "kernel/src/core/scheduler.c"',
            '#include "kernel/src/core/modal_ui.c"',
            '#include "kernel/src/shell/commands/cmd_taskman.c"', 'int main(void) {']
    for t, names in fields.items():
        text.append(f'    printf("{t} size 0 %zu\\n", sizeof({t}));')
        for name in names.split():
            text.append(f'    printf("{t} {name} %zu %zu\\n", offsetof({t}, {name}), sizeof((({t}*)0)->{name}));')
    return '\n'.join([*text, '    return 0;', '}', ''])


def get_layout(folder, old):
    check((folder / 'layout.c').read_text() == layout_source(old), 'layout source')
    layout = {}
    for line in (folder / 'layout.txt').read_text().splitlines():
        t, key, start, size = line.split()
        row = layout.setdefault(t, {})
        check(key not in row and 0 <= int(start) < 32768 and 0 < int(size) <= 32768, 'bad ABI')
        row[key] = int(start), int(size)
    return layout


def offsets(folder, source, old, symbols):
    """Build a size/offset reporter against the exact image tree, without linking any kernel logic."""
    check(sha(source / 'kernel.elf') == sha(folder / 'kernel.elf'), 'wrong build directory')
    generated = folder / 'layout.c'
    generated.write_text(layout_source(old))
    flags = ['gcc', '-std=gnu11', '-O2', '-ffunction-sections', '-fdata-sections', '-fno-builtin',
             '-Wl,--gc-sections', '-DHOBBYOS_MAX_CPUS=2048', '-I', str(source)]
    if b' T selftest_run_all\n' in symbols:
        flags += ['-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_DEBUG_ASSERT=1']
    flags += ['-DHOBBYOS_LOCK_VALIDATOR=' + str(int(KEYS['symbols'](symbols)['g_ui'][1] == 232))]
    flags += ['-MMD', '-MF', 'layout.d', '-o', 'layout', 'layout.c']
    with (folder / 'build.log').open('xb') as out:
        subprocess.run(flags, cwd=folder, check=True, stdout=out, stderr=out, timeout=30,
                       env=dict(os.environ, TMPDIR=str(folder)))
    (folder / 'layout.txt').write_bytes(subprocess.check_output([folder / 'layout'], timeout=5))
    sources = {str(path.relative_to(source)): sha(path) for path in (source / 'kernel').rglob('*.h')}
    for name in ('kernel/src/core/scheduler.c', 'kernel/src/core/modal_ui.c', 'kernel/src/shell/commands/cmd_taskman.c'):
        sources[name] = sha(source / name)
    save(folder / 'layout.json', dict(argv=flags, sources=sources))


def unpack(layout, kind, data):
    out = {}
    check(len(data) == layout[kind]['size'][1], 'ABI ' + kind)
    for name, (offset, size) in layout[kind].items():
        if name == 'size':
            continue
        part = data[offset:offset+size]
        check(len(part) == size, 'ABI bounds')
        if name == 'name':
            out[name] = part.split(b'\0', 1)[0].decode('ascii')
        elif name == 'registry_list':
            out[name] = struct.unpack('<QQ', part)
        else:
            check(size in (1, 2, 4, 8), 'field width')
            out[name] = int.from_bytes(part, 'little')
    return out


@lru_cache(maxsize=4096)
def glyph_bits(value, fg, bg):
    return struct.pack('<8I', *(fg if value & (128 >> x) else bg for x in range(8)))


def pixels(cells, fb, font, width, stride, height):
    """Expand the PSF in the disk image using each cell's actual foreground and background."""
    check(font[:2] == b'\x36\x04' and font[3] == 16 and len(font) >= 4100, 'font geometry')
    lines, colors = [], []
    check(len(cells) == height * 512 * 12 and len(fb) == height * 16 * stride * 4, 'short display')
    for y in range(height):
        start = y * 512 * 12
        row = list(struct.iter_unpack('<B3xII', cells[start:start + width * 12]))
        lines.append(bytes(char for char, _, _ in row).decode('ascii'))
        colors.append([bg for _, _, bg in row])
        for dy in range(16):
            at = ((y * 16 + dy) * stride + 20) * 4
            expected = b''.join(glyph_bits(font[4+char*16+dy], fg, bg) for char, fg, bg in row)
            check(fb[at:at+width*32] == expected, f'GOP pixels differ at row {y}, line {dy}')
    return lines, colors


def screenshot(path, fb, top):
    with Image.open(path) as image:
        check(image.format == 'PNG' and image.mode == 'RGB' and image.size == (2048, 2048), 'display output')
        start = (20 + top * 16) * 2048 * 3
        rgb = image.tobytes()[start:start + len(fb)//4*3]
    check(all(rgb[i::3] == fb[2-i::4] for i in range(3)), 'screen and GOP output differ')


def compact(text):
    return ' '.join(text.split())


def reason(task):
    transition = task['transition']
    if transition == 2:
        return 'exiting'
    if task['state'] == 4:
        return 'exited'
    if transition == 4 or task['wake_intent.stage']:
        return 'waking'
    if task['wait_active'] or transition == 1:
        check(1 <= task['wait_kind'] <= 4, 'unknown wait')
        return ('semaphore', 'timer', 'generic', 'input')[task['wait_kind']-1]
    check(transition == 0 and task['state'] <= 1, 'unknown transition')
    return 'none' if task['state'] else 'runqueue'


class Trial(KEYS['Trial']):
    def __init__(self, folder, old, monitor, proc=None, changes=None):
        super().__init__(folder, 'dual', False, monitor, proc, changes)
        self.v1 = old
        self.info = read_json(folder / 'launch.json')
        self.layout = get_layout(folder, old)
        self.disk_size = (folder / 'disk.img').stat().st_size
        self.kernel_size = (folder / 'kernel.elf').stat().st_size
        self.usb, self.path = True, 'usb'
        self.record = dict(profile=self.record['profile'], shell={}, inventory={}, disk={}, frames={})
        names = (folder / 'symbols.txt').read_text()
        history = re.findall(r'^([0-9a-f]+) 0*bb8000 b g_history$', names, re.M)
        check(len(history) == 1, 'console history symbol')
        self.history = int(history[0], 16)
        self.height = VISIBLE + (6 if old else 10)
        self.font = (folder / 'font.psf').read_bytes()
        self.inputs = self.moves = self.pages = self.padding = 0
        self.previous = None
        self.witnessed_ui_cpu = False

    def fetch(self, label, addr, size, physical=False):
        if size <= 32768:
            return self.read(label, addr, size, physical)
        check(label not in self.seen and size <= 4 * 1024**2 and
              (0x80000000 <= addr < addr + size <= 0x81000000 if physical else
               self.history <= addr < addr + size <= self.history + 2000*512*12), 'display bounds')
        self.seen.add(label)
        path = f'samples/{label}.bin'
        cmd = ('p' if physical else '') + f'memsave {addr:#x} {size} {path}'
        check(self.call('human-monitor-command', {'command-line': cmd}) == '', 'display readback')
        data = self.changes[path] if path in self.changes else (self.folder / path).read_bytes()
        check(len(data) == size, 'short display readback')
        return data

    def typed(self, kind, raw):
        return unpack(self.layout, kind, raw)

    def object(self, label, kind, address):
        return self.typed(kind, self.read(label, address, self.layout[kind]['size'][1]))

    def geometry(self, boot):
        gop = re.findall(r'^\[UEFI\]\[GOP\] FINAL mode=0x[0-9A-F]+ W=(\S+) H=(\S+) '
                         r'PPSL=(\S+) FB=(\S+) Size=(\S+)$', boot, re.M)
        check(len(gop) == 1 and [int(x, 16) for x in gop[0]] == [2048,2048,2048,0x80000000,0x1000000],
              'unexpected framebuffer')
        width = u32(self.variable('cols', 'g_max_cols', 4))
        rows = u32(self.variable('rows', 'g_max_rows', 4))
        check((width, rows) == (251, 125), 'terminal geometry')
        self.width, self.y = width, rows - self.height
        check(self.variable('buffered', 'g_buffering_enabled', 1) == b'\0', 'expected direct framebuffer')
        self.record['geometry'] = dict(width=width, rows=rows, top=self.y, height=self.height)
        # Shorten the visible area with actual submissions. Keep Enter and
        # Page Down in the same physical keyboard ring without wrapping it.
        self.type(0, 'clear')
        self.completed('clear')
        pos = u32(self.variable('origin', 'g_cursor_y', 4))
        for n in range(1, 7):
            self.type(0, 'mem')
            self.wait(POWER['MEM'], n)
            self.completed(f'mem{n}')
            y = u32(self.variable(f'mem{n}-y', 'g_cursor_y', 4))
            check(pos < y <= self.y-1, 'terminal cursor')
            delta, pos = y - pos, y
            if self.y - 1 - pos < delta:
                break
        self.record['before_mem'] = n
        self.padding = self.y - 1 - pos
        check(0 <= self.padding <= 40, 'padding')
        for _ in range(self.padding):
            self.tap(0, 'ret')
        self.completed('anchor')
        check(u32(self.variable('anchor-y', 'g_cursor_y', 4)) == self.y-1, 'scroll origin')

    def registry(self, label, count):
        entries = {}
        head = self.sym['g_all_tasks'][0]
        node, last = struct.unpack('<QQ', self.variable(label + '-head', 'g_all_tasks', 16))
        offset = self.layout['task_t']['registry_list'][0]
        before = head
        for i in range(count):
            check(node != head, 'registry shorter than model')
            item = self.object(f'{label}-task{i}', 'task_t', node-offset)
            successor, prev = item.pop('registry_list')
            check(item['id'] not in entries and prev == before and item['registry_registered'] == 1,
                  'unstable registry')
            item['address'] = node-offset
            entries[item['id']] = item
            before, node = node, successor
        check(node == head and before == last and
              u32(self.variable(label + '-count', 'g_all_tasks_count', 4)) == count, 'registry population')
        return entries

    def cpu_states(self, cut):
        addr, length = self.sym['g_scheduler_cpus']
        size = self.layout['scheduler_cpu_state_t']['size'][1]
        check(size * 2048 == length, 'scheduler CPU layout')
        return [self.object(f'{cut}-cpu{slot}', 'scheduler_cpu_state_t', addr + slot*size)
                for slot in range(4)]

    def intervals(self, cpus, stamp, model, live):
        # The tick-published task counter can trail the model sample. For
        # every interval still open across both observations, independently
        # project the raw per-CPU anchor to the model's exact timestamp.
        projected = {}
        check(sorted(t['current_cpu_slot'] for t in model if t['on_cpu']) == list(range(4)),
              'missing or duplicate sampled CPU')
        for slot, cpu in enumerate(cpus):
            iv = {k.removeprefix('accounting.interval.'):v for k,v in cpu.items()}
            owner = live.get(iv['owner.id'])
            check(slot == cpu['slot'] == iv['slot'] and iv['active'] == cpu['accounting.ready'] == 1
                  and not cpu['accounting.first_error'] and iv['start_ns'] and owner and
                  owner['address'] == cpu['current'] and owner['on_cpu'] and owner['current_cpu_slot'] == slot
                  and owner['lifecycle_generation'] == iv['owner.lifecycle_generation'] and
                  owner['runtime_ns_total'] >= iv['task_base_ns'], 'active CPU owner')
            if iv['start_ns'] <= stamp:
                projected[owner['id']] = (slot, iv['task_base_ns'] + stamp - iv['start_ns'])
        return projected

    def observe(self, key):
        # Stop only between completed frames. A busy observation is retained
        # in the trace and retried with the same input, never a second key.
        self.pause(.4)
        for attempt in range(10):
            cut = f'{key}-{attempt}'
            self.call('stop')
            check(self.call('query-status')['status'] == 'paused', 'stop not confirmed')
            batch = u32(self.variable(cut + '-batch', 'g_console_batch', 4))
            active = self.typed('modal_ui_runtime_t', self.variable(cut + '-ui', 'g_ui'))['active_context']
            ctx = self.object(cut + '-ctx', 'modal_ui_context_t', active)
            check(ctx['canary_begin'] == 0x4d4f44414c554931 and ctx['name'] == 'taskman-ui' and
                  ctx['context_state'] == 4 and ctx['entry_started'] and not ctx['entry_completed'],
                  'inactive UI')
            state = self.object(cut + '-model', 'taskman_ui_context_t', ctx['user_ctx'])
            cpus = self.cpu_states(cut)
            # The shell holds its outer console batch across command dispatch.
            # The UI adds a second batch only while constructing a frame.
            if (batch == 1 and not any(c['handoff.active'] for c in cpus) and
                    state['inputs'] == self.inputs and state['full_frames'] >= 2 and
                    (not self.previous or state['full_frames'] > self.previous['full_frames'])):
                break
            self.call('cont')
            self.pause(.10)
        else:
            raise RuntimeError('no completed frame ' + key)
        n = state['model.count']
        check(10 <= n == state['model.total'] < 32 and state['model.tasks'] and
              state['layout.visible_task_rows'] == VISIBLE and state['layout.region_y'] == self.y and
              state['layout.region_x'] == state['layout.mode'] == 0 and
              state['layout.region_height'] == self.height and state['layout.region_width'] == self.width and
              state['refresh_ms'] == REFRESH, 'visual geometry')
        stride = self.layout['task_snapshot_t']['size'][1]
        tasks = self.read(key + '-snapshots', state['model.tasks'], stride * n)
        model = [self.typed('task_snapshot_t', tasks[i:i+stride]) for i in range(0, len(tasks), stride)]
        live = self.registry(key, n)
        start = u32(self.variable(key + '-start', 'g_view_start_line', 4)) + self.y
        check(start + self.height <= 2000, 'console ring wrap')
        cells = self.fetch(key + '-cells', self.history + start * 512 * 12, self.height * 512 * 12)
        fb = self.fetch(key + '-gop', 0x80000000 + (20 + self.y * 16) * 8192, self.height * 16 * 8192, True)
        if key in ('pgdn', 'end'):
            check(self.call('screendump', dict(filename=f'{key}.png', format='png')) == {}, 'PNG capture')
        self.call('cont')
        lines, colors = pixels(cells, fb, self.font, self.width, 2048, self.height)
        if key in ('pgdn', 'end'):
            screenshot(self.folder / f'{key}.png', fb, self.y)
        if self.proc:
            (self.folder / f'{key}.txt').write_text('\n'.join(lines)+'\n')
        else:
            check((self.folder / f'{key}.txt').read_text() == '\n'.join(lines)+'\n', 'text derivation')
        self.frame(key, lines, colors, state, model, live, cpus)
        self.previous = state

    def sampling_grid(self, state, previous):
        period = state['refresh_ms']
        tick = state['model.sample_time_ns'] // 1_000_000
        deadline = state['next_sample_ms']
        check(state['route_generation'] == self.route and
              deadline-period <= tick < deadline, 'sample outside modal period')
        if previous:
            frames = state['full_frames'] - previous['full_frames']
            check(frames > 0 and deadline - previous['next_sample_ms'] == frames*period,
                  'skipped or shifted refresh deadline')

    def frame(self, key, lines, colors, state, model, live, cpus):
        n, total_pages = len(model), (len(model) + VISIBLE - 1) // VISIBLE
        expected = {'open': 0, 'down': 1, 'up': 0, 'pgdn': VISIBLE, 'aged': VISIBLE,
                    'end': n - 1, 'pgup': n - VISIBLE - 1, 'home': 0}[key]
        selected = model[expected]
        if not self.v1:
            self.sampling_grid(state, self.previous)
        page = expected // VISIBLE
        lo, hi = page * VISIBLE, min(n, (page+1) * VISIBLE)
        if self.previous:
            self.moves += expected != self.previous['nav.selected_index']
            self.pages += page != self.previous['nav.page_index']
            check(state['model.sample_time_ns'] > self.previous['model.sample_time_ns'] and
                  state['model.registry_generation'] == self.previous['model.registry_generation'],
                  'stale frame or changing registry')
        for name, value in dict(selected_index=expected, selected_id=selected['id'], page_index=page,
                                page_count=total_pages, first_visible=lo, last_visible=hi-1,
                                selection_changes=self.moves, page_changes=self.pages).items():
            check(state['nav.' + name] == value, 'navigation ' + name)
        check(0 < state['model.sample_time_ns'] <= state['last_full_frame_ns'] and
              not any(state[k] for k in ('model.truncated', 'model.allocation_failed', 'ignored',
                                        'render_failures', 'fallback_frames')), 'partial report')
        check([t['id'] for t in model] == sorted(live), 'registry identity or sort')
        projected = self.intervals(cpus, state['model.sample_time_ns'], model, live)
        for t in model:
            task = live[t['id']]
            check(t['id'] and t['lifecycle_generation'] and all(t[name] == task[name] for name in
                  ('name','lifecycle_generation','flags','task_class')) and
                  t['schedule_count'] <= task['schedule_count'], 'registry comparison')
            if t['id'] in projected:
                check((t['current_cpu_slot'], t['runtime_ns_total']) == projected[t['id']],
                      'active interval projection')
            else:
                check(t['runtime_ns_total'] <= task['runtime_ns_total'], 'runtime after closed interval')
            check(t['state'] < len(STATES) and t['task_class'] < len(CLASSES) and
                  t['on_cpu'] == t['is_current'] and
                  (t['current_cpu_slot'] < 4 if t['on_cpu'] else t['current_cpu_slot'] == 0xffffffff),
                  'CPU or class')
            if t['flags'] & 1:
                slot = t['last_cpu_slot']
                check(t['name'] == 'idle/cpu' + str(slot) and slot < 4 and
                      cpus[slot]['idle'] == task['address'] and task['affinity.restricted'] and
                      task['affinity.allowed.words[0]'] == 1 << slot,
                      'idle ownership')
            if not self.v1:
                # The registry contains the underlying mask. On this
                # workload each idle is inherently local, the rest unbound.
                idle = bool(t['flags'] & 1)
                check(t['is_idle'] == idle and (idle or not task['affinity.restricted']) and
                      t['affinity_restricted'] == int(idle) and t['allowed_count'] == (1 if idle else 4)
                      and t['first_allowed_cpu'] == (t['last_cpu_slot'] if idle else 0), 'allowed CPUs')
                check(t['last_run_end_ns'] <= min(task['last_run_end_ns'], state['model.sample_time_ns']) and
                      (t['last_run_slot'] < 4 if t['last_run_end_ns'] else t['last_run_slot'] == 0xffffffff),
                      'last completed slice')
                if t['last_run_end_ns'] and t['last_run_end_ns'] == task['last_run_end_ns']:
                    check(t['last_run_slot'] == task['last_run_slot'], 'last execution CPU')
            if t['id'] == self.shell_id:
                # The owner waits until Esc. Compare both sides of the render
                # with the task itself rather than assuming every row is idle.
                check(t['name'] == 'shell-thread' and t['state'] == 2 and t['task_class'] == 0 and
                      t['wait_active'] == t['wait_kind'] == 1 and t['wait_generation'] and
                      all(t[name] == task[name] for name in SNAP.split()), 'blocked shell identity')
                if not self.v1:
                    check(0 < t['last_run_end_ns'] == task['last_run_end_ns'] and
                          t['last_run_slot'] == task['last_run_slot'], 'blocked shell last execution')
            if t['id'] == self.ui_id:
                # The UI ran to sample and then waited on the modal queue.
                check(t['name'] == 'taskman-ui' and t['state'] == t['on_cpu'] == 1 and
                      t['task_class'] == 0 and t['current_cpu_slot'] == t['last_cpu_slot'],
                      'running UI')
                if not self.v1 and task['state'] == 2 and not task['on_cpu'] and not task['wake_reason']:
                    queue = self.sym['g_modal_queue'][0]
                    head = queue + self.layout['input_queue_t']['waiters.head'][0]
                    check(task['wait_active'] and task['wait_kind'] == 4 and
                          task['wait_generation'] > t['wait_generation'] and
                          task['wait_object_key'] == queue and task['queue_membership'] == 3 and
                          task['list.next'] == head == task['list.prev'] and
                          task['last_run_end_ns'] >= state['model.sample_time_ns'],
                          'UI modal queue after capture')
                    if task['schedule_count'] == t['schedule_count']:
                        check(task['last_run_slot'] == t['current_cpu_slot'], 'UI final CPU')
                        self.witnessed_ui_cpu = True
        check(model[VISIBLE]['id'] == self.shell_id and model[-1]['id'] == self.ui_id,
              'missing selected owners')
        title = 'HobbyOS TASKMAN' + ('' if self.v1 else ' V2')
        check(compact(lines[0]) == f'{title} WIDE | {REFRESH} ms | Page {page+1}/{total_pages}',
              'page title')
        run, ready, block, sleep, dead = [sum(t['state'] == i for t in model) for i in (1,0,2,3,4)]
        check(compact(lines[1]) == f'TASKS Total {n} Run {run} Ready {ready} Block {block} Sleep {sleep} '
              f'Zomb {dead} VIEW Showing {lo+1}-{hi} of {n}' and
              re.fullmatch(r'SYSTEM CPUs 4 Up [0-9:]+ CAPTURED ' + f'{n}/{n}', compact(lines[2])),
              'task census')
        column = 'USER' if self.v1 else 'KIND'
        memory = 'MEM~' if self.v1 else 'LIVE'
        check(compact(lines[3]) == f'PID {column}|CPU LCPU AFF|STATE CLASS Q| TIME+ %CPU|KILL {memory}|NAME',
              'table header')
        for i in range(VISIBLE):
            row = lines[4+i]
            if i + lo >= hi:
                check(not row.strip(), 'stale row')
                continue
            task = model[i+lo]
            chosen = i + lo == expected
            check(row[0] == ('>' if chosen else ' ') and
                  set(colors[4+i]) == {0xff245a8d if chosen else 0xff000022}, 'selection highlight')
            parts = row[1:].split('|')
            flags = live[task['id']]['flags']
            kind = 'Idle' if flags & 1 else 'Sys' if flags & 2 else 'User' if flags & 4 else '-'
            check(len(parts) == 6 and parts[0].split() == [str(task['id']), 'Root' if self.v1 else kind] and
                  parts[2].split()[:2] == [STATES[task['state']], CLASSES[task['task_class']]] and
                  parts[-1].strip() == task['name'], 'row identity, kind, class or state')
            self.cpu_row(parts[1].split(), task)
            minutes, ms = divmod(task['runtime_ns_total']//1_000_000, 60_000)
            check(parts[3].split()[0] == f'{minutes:02}:{ms//1000:02}.{ms%1000:03}', 'TIME+')
        check(compact(lines[-2]) == f"Selected PID {selected['id']} {selected['name']} "
              f"Page {page+1}/{total_pages} | Showing {lo+1}-{hi}/{n}" and
              compact(lines[-1]) == 'ESC Exit | Up/Down Select | PgUp/PgDn Page | Home/End Jump',
              'selection footer')
        if not self.v1:
            check(compact(lines[-6]).startswith('RAM used ') and 'Heap live/reserved ' in lines[-6]
                  and 'Reap pending ' in lines[-6] and compact(lines[-5]).startswith('Fixed ')
                  and all(field in lines[-5] for field in ['Live ', 'Delta ', 'Peak ', 'Interval ']),
                  'live memory panel')
            self.detail(key, lines[-4:-2], state, selected, live[selected['id']])
        self.record['frames'][key] = dict(state=state, selected=model[state['nav.selected_index']],
                                          registry=list(live.values()), model=model, cpus=cpus,
                                          projected_ids=sorted(projected))

    def cpu_row(self, parts, t):
        cpu = str(t['current_cpu_slot']) if t['on_cpu'] else '-'
        slot = t['last_cpu_slot'] if self.v1 else t['last_run_slot']
        last = '-' if slot == 0xffffffff else str(slot)
        allowed = 'Any' if self.v1 else str(t['first_allowed_cpu']) if t['affinity_restricted'] else 'All'
        check(parts == [cpu, last, allowed], f'CPU columns {parts} vs {cpu} {last} {allowed}')

    def detail(self, key, lines, state, selected, task):
        check(state['nav.selected_generation'] == selected['lifecycle_generation'], 'wrong generation')
        cpu = str(selected['current_cpu_slot']) if selected['on_cpu'] else '-'
        last = str(selected['last_run_slot']) if selected['last_run_end_ns'] else '-'
        allowed = str(task['last_cpu_slot']) if task['flags'] & 1 else 'all 0-3'
        wait = reason(selected)
        check(compact(lines[0]) == f'CPU {cpu} | Last {last} | Allowed {allowed} | Wait {wait}',
              'selected CPU or wait ' + compact(lines[0]))
        stamp = state['model.sample_time_ns']
        end = selected['last_run_end_ns']
        check(0 <= end <= stamp, 'sample clock')
        since = 'active' if selected['on_cpu'] else f'{(stamp-end)//1000000}ms ago' if end else 'never'
        changed = bool(state['model.capture_changed'] or state['nav.selection_changed'])
        check(not state['model.capture_stale'], 'stale selected task')
        age = re.fullmatch(r'Last run (.+) \| Sample (\d+)ms old \| Gen (\d+)( \| CHANGED)?',
                           compact(lines[1]))
        check(age and age[1] == since and int(age[3]) == selected['lifecycle_generation'] and
              bool(age[4]) == changed and
              int(age[2]) <= (state['last_full_frame_ns'] - stamp) // 1000000,
              'selected progress or sample age ' + compact(lines[1]))
        if key == 'aged':
            previous = self.record['frames']['pgdn']
            # Each observation must fall inside its own period. Late delivery
            # on one tick leaves the following absolute deadline unchanged.
            self.sampling_grid(state, previous['state'])
            check(selected == previous['selected'] and stamp > previous['state']['model.sample_time_ns'],
                  'selected blocked task changed or did not age')

    def run(self):
        self.call('qmp_capabilities')
        check(self.call('query-uuid')['UUID'] == self.info['uuid'], 'guest identity')
        BASE['Trial'].disk(self, 'cold', 'cold')
        self.call('cont')
        BASE['Trial'].boot(self)
        self.geometry(self.wait(POWER['READY']))
        BASE['Trial'].disk(self, 'loaded', 'loaded')
        BASE['Trial'].hardware(self, 'before')
        self.type(0, f'taskman {REFRESH}')
        text = self.wait(re.escape(KEYS['TASKMAN']))
        owners = re.findall(r'\[TASKMAN\]\[OWNER\] shell_id=(\d+) ui_id=(\d+) distinct=1', text)
        check(len(owners) == 1, 'UI owner')
        self.shell_id, self.ui_id = map(int, owners[0])
        self.route = 2
        for key in STEPS:
            if key not in ('open', 'aged'):
                self.tap(0, key)
                self.inputs += 1
            self.observe(key)
        self.tap(0, 'esc')
        self.wait(r'\[MODAL\] session_end OK')
        self.wait(r'\[REAPER\] FREE id=' + str(self.ui_id) + r' generation=\d+ reason=NORMAL stack_bytes=16384')
        if not self.production:
            self.wait(r'\[STACK_GUARD\]\[RETIRE\] .* task=' + str(self.ui_id) + r' .* status=COMPLETE crc=[0-9a-f]+$')
        self.line('shell-return', '')
        self.route = 3
        self.type(0, 'cpu')
        self.wait(KEYS['CPU'])
        self.completed('cpu')
        self.type(0, 'mem')
        self.wait(POWER['MEM'], self.record['before_mem'] + 1)
        self.completed('memory')
        self.record['stats'] = self.typed('taskman_stats_t', self.variable('stats', 'g_taskman_stats'))
        for name in ('keyboard', 'default', 'modal'):
            self.queue(name, name)
        BASE['Trial'].hardware(self, 'after')
        BASE['Trial'].disk(self, 'after', 'retained')
        check(self.call('query-status')['status'] == 'running', 'inactive guest')
        self.call('quit')
        return self.record


def launch(folder, old, image, firmware, source, ram_mib=1024):
    role = "control"
    folder.mkdir()
    (folder / 'samples').mkdir()
    inputs = BOOT['prepare'](folder, image, role, None)
    (folder / 'disk.img').chmod(0o400)
    check(((inputs['disk.img'], inputs['kernel.elf']) in OLD.values()) == old, 'wrong baseline image')
    data = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    (folder / 'symbols.txt').write_bytes(data)
    offsets(folder, source, old, data)
    subprocess.run(['mcopy', '-i', folder / 'disk.img', '::/EFI/fonts/zap-light16.psf', folder / 'font.psf'],
                   check=True, timeout=10)
    inputs['font.psf'] = sha(folder / 'font.psf')
    code, variables = [firmware / x for x in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd')]
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder / 'vars.fd')
    ident = str(uuid.uuid4())
    argv = BASE['command'](role, ident, code)
    argv[argv.index('-m')+1] = f'{ram_mib}M'
    save(folder / 'launch.json', dict(command=argv, uuid=ident, inputs=inputs, code=str(code)))
    start = time.monotonic_ns()
    with (folder / 'qemu.log').open('xb') as err, (folder / 'qmp.jsonl').open('x') as trace, \
         socket.socket(socket.AF_UNIX) as sock:
        proc = subprocess.Popen(argv, cwd=folder, stdin=subprocess.DEVNULL, stdout=err, stderr=err)
        try:
            while not (folder / 'qmp').exists():
                check(proc.poll() is None, 'launch failed')
                POWER['remaining'](start + 10 * NS)
                time.sleep(.02)
            sock.settimeout(3)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            with sock.makefile('rb') as stream:
                q = POWER['Monitor'](sock, stream, trace, folder, start)
                check('QMP' in q.receive(start + 10 * NS), 'missing greeting')
                trial = Trial(folder, old, q, proc)
                save(folder / 'observed.json', trial.run())
                check(proc.wait(timeout=5) == 0, 'QEMU exit')
                try:
                    while q.receive(time.monotonic_ns() + NS) is not None:
                        pass
                except ConnectionResetError:
                    pass
        finally:
            forced = proc.poll() is None
            if forced:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            save(folder / 'process.json', dict(exit=proc.returncode, forced=forced,
                                               elapsed_ns=time.monotonic_ns() - start))
    check(sha(code) == inputs[code.name] and sha(variables) == inputs[variables.name], 'firmware changed')


def monitor(rows, size):
    """Match each STOP and RESUME to the explicit command and its QMP acknowledgment."""
    keep = []
    mode = 'prelaunch'
    pending = None
    ns = serial = 0
    cuts = []
    for row in rows:
        msg = json.loads(row['wire'])
        check(row['wire'].endswith('\n') and row['direction'] in ('tx', 'rx') and
              ns <= row['ns'] <= 140 * NS and serial <= row['serial'] <= size, 'trace order')
        ns, serial = row['ns'], row['serial']
        if row['direction'] == 'tx' and msg['execute'] in ('cont', 'stop'):
            check(pending is None, 'duplicate transition')
            pending = 'RESUME' if msg['execute'] == 'cont' else 'STOP'
        if msg.get('event') in ('STOP', 'RESUME'):
            check(row['direction'] == 'rx' and pending == msg['event'] and
                  (mode == 'running') == (pending == 'STOP'), 'unsolicited pause or resume')
            first = mode == 'prelaunch'
            if pending == 'STOP':
                mode = 'paused'
                cuts.append([ns])
            else:
                mode = 'running'
                if not first:
                    cuts[-1].append(ns)
            pending = None
            if not first:
                continue
        keep.append(row)
    check(not pending and mode == 'running' and len(cuts) >= len(STEPS) and
          all(len(c) == 2 and 0 < c[1] - c[0] < 3 * NS for c in cuts), 'invalid observation stops')
    q = KEYS['Replay'](keep, size)
    q.cuts = cuts
    return q


def replay(folder, old, rows, changes=None):
    q = monitor(rows, (folder / 'console.log').stat().st_size)
    trial = Trial(folder, old, q, changes=changes)
    result = trial.run()
    check(len(q.calls) == q.seq and q.events == ['RESUME','SHUTDOWN'], 'unexpected guest events')
    text = POWER['decode'](trial.text)
    check(not re.search(KEYS['FATAL'], text) and trial.text.endswith(b'\n') and
          text.count('[KERNEL] ENTRY OK') == text.count('[KERNEL] Entering Main Loop.') == 1 and
          text.count('[MODAL] session_begin OK') == text.count('[MODAL] session_end OK') ==
          text.count(KEYS['TASKMAN']) == 1, 'modal closure or boot failure')
    # Cross-check immutable metadata against the independent creation stream.
    issued = re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=(\S+) flags=(0x[0-9a-fA-F]+) '
                        r'class=(\w+) source=(.+)$', text, re.M)
    for task in result['frames']['open']['registry']:
        origin = 'idle slot=' + str(task['last_cpu_slot']) if task['flags'] & 1 else 'kthread'
        rows_for_id = [(name, int(bits, 16), cls, source) for pid, name, bits, cls, source in issued
                       if int(pid) == task['id']]
        check(rows_for_id == [(task['name'], task['flags'], CLASSES[task['task_class']].upper(), origin)],
              'creation mismatch ' + task['name'])
    before, after = text.split('[MODAL] session_end OK')
    check(before.count('[MEM][SUMMARY]') == len(re.findall(POWER['MEM'], before, re.M)) ==
          result['before_mem'] and before.count('[CPU][SUMMARY]') == 0 and
          len(re.findall(r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ', after, re.M)) == 1 and
          re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', after, re.M) == list('0123') and
          after.count('[MEM][SUMMARY]') == len(re.findall(POWER['MEM'], after, re.M)) == 1,
          'shell return')
    stats = result['stats']
    expected = dict.fromkeys(stats, 0)
    expected.update(sessions=1, frames=stats['frames'], inputs=trial.inputs + 1, full_frames=stats['frames'],
                    selection_changes=trial.moves, page_changes=trial.pages,
                    last_session_full_frames=stats['frames'], last_selected_id=trial.previous['nav.selected_id'])
    check(stats == expected and stats['frames'] >= trial.previous['full_frames'] and
          trial.pages == 2 and trial.moves == 6 and (old or trial.witnessed_ui_cpu),
          'modal lifecycle statistics or UI input wait witness')
    raw = trial.changes.get('keyboard.pcap', (folder / 'keyboard.pcap').read_bytes())
    check(KEYS['packets'](raw) == [(trial.rings[0] + i*16, 1, h) for i,h in enumerate(trial.hid[0])],
          'wrong USB route, TRB or report')
    return result, q.cuts


def controls(folder, old, rows, observed):
    """Each refusal is semantic. Saved digests and the positive verdict are not the oracle."""
    rejected = {}

    def refuse(label, changes=None, trace=None):
        try:
            replay(folder, old, trace or rows, changes)
        except (RuntimeError, ValueError, struct.error) as exc:
            rejected[label] = str(exc)
            return
        raise RuntimeError('accepted negative control ' + label)

    def flip(label, sample, offset):
        path = 'samples/' + sample + '.bin'
        data = bytearray((folder / path).read_bytes())
        data[offset] ^= 1
        refuse(label, {path: bytes(data)})

    layout = get_layout(folder, old)
    snap = layout['task_snapshot_t']
    stride = snap['size'][1]
    log = (folder / 'console.log').read_bytes()
    refuse('missing shell wait', {'console.log': log.replace(b'shell=BLOCKED', b'shell=RUNNING')})
    refuse('wrong creation flags', {'console.log': log.replace(b'name=rcu flags=0x0', b'name=rcu flags=0x1')})
    refuse('lost USB report', {'keyboard.pcap': (folder / 'keyboard.pcap').read_bytes()[:-1]})
    refuse('missing VM pause', trace=[row for row in rows if json.loads(row['wire']).get('event') != 'STOP'])
    flip('changed pixel', 'open-gop', 20*4)
    flip('wrong header color', 'open-cells', 3*512*12 + 8)
    flip('keyboard source', 'keyboard', 2)
    flip('modal generation', 'modal', 24)
    flip('missing cleanup', 'stats', layout['taskman_stats_t']['visual_workspace_live'][0])
    first = observed['frames']['open']
    for field in ['id', 'lifecycle_generation', 'flags', 'task_class', 'state', 'current_cpu_slot']:
        flip('first snapshot ' + field, 'open-snapshots', snap[field][0])
    for field in ['wait_kind', 'wait_generation', 'wait_active', 'lifecycle_generation']:
        n = next(i for i,t in enumerate(first['registry']) if t['name'] == 'shell-thread')
        flip('blocked owner ' + field, f'open-task{n}', layout['task_t'][field][0])
    attempt = max(int(p.name.split('-')[1]) for p in (folder / 'samples').glob('open-*-model.bin'))
    cpu = layout['scheduler_cpu_state_t']
    flip('CPU owner generation', f'open-{attempt}-cpu0', cpu['accounting.interval.owner.lifecycle_generation'][0])
    idle = next(i for i,t in enumerate(first['registry']) if t['name'] == 'idle/cpu0')
    flip('idle affinity mask', f'open-task{idle}', layout['task_t']['affinity.allowed.words[0]'][0])
    anchor = next((key for key in STEPS if observed['frames'][key]['projected_ids']), None)
    check(anchor, 'no active-interval witness')
    frame = observed['frames'][anchor]
    slot = next(t['current_cpu_slot'] for t in frame['model'] if t['id'] in frame['projected_ids'])
    index = max(int(p.name.split('-')[1]) for p in (folder / 'samples').glob(anchor + '-*-model.bin'))
    flip('CPU projection base', f'{anchor}-{index}-cpu{slot}', cpu['accounting.interval.task_base_ns'][0])
    for name in ('nav.selected_id','nav.page_index','nav.last_visible'):
        flip('wrong ' + name, f'open-{attempt}-model', layout['taskman_ui_context_t'][name][0])
    if not old:
        for field in ('next_sample_ms', 'route_generation'):
            flip('wrong '+field, f'open-{attempt}-model', layout['taskman_ui_context_t'][field][0])
        key, n = next((key,i) for key in STEPS for i,t in enumerate(observed['frames'][key]['registry'])
                      if t['name'] == 'taskman-ui' and t['state'] == 2 and not t['on_cpu'] and not t['wake_reason'])
        for field in ('wait_kind', 'wait_object_key', 'list.next', 'list.prev', 'queue_membership'):
            flip('modal waiter '+field, f'{key}-task{n}', layout['task_t'][field][0])
        flip('wrong generation', f'open-{attempt}-model',
             layout['taskman_ui_context_t']['nav.selected_generation'][0])
        for field in ('last_run_end_ns', 'last_run_slot', 'allowed_count', 'affinity_restricted'):
            flip('shell ' + field, 'pgdn-snapshots', VISIBLE * stride + snap[field][0])
        flip('wrong idle CPU', 'open-snapshots', snap['first_allowed_cpu'][0])
        flip('wrong idle identity', 'open-snapshots', snap['is_idle'][0])
        flip('unreported task change', f'open-{attempt}-model',
             layout['taskman_ui_context_t']['model.capture_changed'][0])
        flip('stale task still visible', f'open-{attempt}-model',
             layout['taskman_ui_context_t']['model.capture_stale'][0])
        # Challenge the content checks separately from the framebuffer check.
        # A self-consistent image of a stale or false value is still wrong.
        guest = Trial(folder, old, None)
        selected = observed['frames']['pgdn']
        owner = next(t for t in selected['registry'] if t['name'] == 'shell-thread')
        lines = (folder / 'pgdn.txt').read_text().splitlines()[-4:-2]
        task = selected['selected']
        guest.detail('pgdn', lines, selected['state'], task, owner)
        for label, n, pattern, value in (
                ('wrong selected wait', 0, r'Wait semaphore', 'Wait none'),
                ('wrong allowed set', 0, r'Allowed all 0-3', 'Allowed 0'),
                ('wrong last run', 1, r'Last run \d+ms ago', 'Last run active'),
                ('wrong age', 1, r'Sample \d+ms old', 'Sample 999999ms old'),
                ('wrong owner generation', 1, r'Gen \d+', 'Gen 0')):
            modified = lines.copy()
            modified[n] = re.sub(pattern, value, modified[n])
            try:
                guest.detail('pgdn', modified, selected['state'], task, owner)
            except RuntimeError as exc:
                rejected[label] = str(exc)
                continue
            raise RuntimeError('accepted negative control ' + label)
    return rejected


def verify(folder, old):
    process = read_json(folder / 'process.json')
    check(not process['forced'] and process['exit'] == 0 and not (folder / 'qemu.log').read_bytes(),
          'unclean exit')
    launch_info = read_json(folder / 'launch.json')
    inputs = launch_info['inputs']
    check(launch_info['command'] == BASE['command']('control', launch_info['uuid'], launch_info['code']) and
          all(sha(folder / k) == inputs[k] for k in ('disk.img', 'kernel.elf', 'BOOTX64.EFI', 'font.psf')),
          'launch mismatch or changed media')
    for path, name in (('::/kernel.elf', 'kernel.elf'), ('::/EFI/BOOT/BOOTX64.EFI', 'BOOTX64.EFI'),
                       ('::/EFI/fonts/zap-light16.psf', 'font.psf')):
        raw = subprocess.check_output(['mtype', '-i', folder / 'disk.img', path], timeout=10)
        check(raw == (folder / name).read_bytes(), 'wrong input ' + name)
    names = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    check(names == (folder / 'symbols.txt').read_bytes(), 'ELF mismatch')
    rows = [json.loads(line) for line in (folder / 'qmp.jsonl').read_text().splitlines()]
    check(rows[-1]['ns'] <= process['elapsed_ns'] <= 145 * NS, 'process timing')
    observed, cuts = replay(folder, old, rows)
    check(((inputs['disk.img'], inputs['kernel.elf']) == OLD[observed['profile']]) == old and
          read_json(folder / 'observed.json') == observed, 'closed samples differ')
    refused = controls(folder, old, rows, observed)
    focus = {}
    for key in STEPS:
        frame = observed['frames'][key]
        lines = (folder / (key + '.txt')).read_text().splitlines()
        shown = frame['state']['nav.selected_index'] % VISIBLE
        focus[key] = dict(selected=compact(lines[4+shown]), details=[] if old else
                          [compact(line) for line in lines[-4:-2]], caption=compact(lines[0]),
                          projected_ids=frame['projected_ids'],
                          sample_ns=frame['state']['model.sample_time_ns'],
                          rendered_ns=frame['state']['last_full_frame_ns'])
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*')) if p.is_file()}
    return dict(inputs=inputs, profile=observed['profile'], stats=observed['stats'], cuts_ns=cuts,
                reports=observed['usb']['after']['reports'], events=observed['events'],
                pixels=len(STEPS)*observed['geometry']['height']*observed['geometry']['width']*8*16,
                focus=focus, refused=refused, hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--source', type=Path, help='matching build tree for layout extraction, default image parent')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--baseline', action='store_true', help='only the pinned previous production or lab build')
    parser.add_argument('--replay', type=Path, help='read closed evidence without compiling or launching a VM')
    args = parser.parse_args()
    os.umask(0o077)
    scripts = {name: sha(HERE / name) for name in SCRIPTS}
    if args.replay:
        if args.image or args.source or args.output or args.baseline:
            parser.error('use --replay on its own')
        root = args.replay.resolve(strict=True)
        saved = read_json(root / 'receipt.json')
        digest = saved['image']
        old = digest in {pair[0] for pair in OLD.values()}
        check(not (root / 'refusal.json').exists(), 'refused guest')
    else:
        if not args.image or not args.output or not args.image.is_file():
            parser.error('provide --image and a new --output')
        root = args.output.resolve()
        check(not root.is_relative_to(HERE.parent), 'use a new evidence directory outside the project')
        root.mkdir(parents=True)
        digest, old = sha(args.image), args.baseline
        save(root / 'inputs.json', dict(image=digest, scripts=scripts))
    try:
        check(read_json(root / 'inputs.json') == dict(image=digest, scripts=scripts), 'input changed')
        if not args.replay:
            launch(root / 'guest', old, args.image, args.firmware.resolve(strict=True),
                   (args.source or args.image.parent).resolve(strict=True))
        result = verify(root / 'guest', old)
        check(result['inputs']['disk.img'] == digest and (args.replay or sha(args.image) == digest) and
              all(sha(HERE / name) == scripts[name] for name in scripts), 'changed input')
        status = 'BASELINE_TASKMAN_V1' if old else 'PASS_TASKMAN_LIVE'
        receipt = dict(status=status, scripts=scripts, image=digest, result=result)
        if args.replay:
            check(receipt == saved, 'evidence changed')
        else:
            save(root / 'receipt.json', receipt)
    except Exception as exc:
        if not args.replay:
            save(root / 'refusal.json', dict(status='REFUSED', error=str(exc)))
        print('REFUSED', exc, file=sys.stderr)
        return 1
    print('REPLAY' if args.replay else 'COLLECT', status, result['profile'], len(result['refused']),
          sha(root / 'receipt.json'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
