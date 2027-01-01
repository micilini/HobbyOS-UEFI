#!/usr/bin/env python3
"""Verify live task memory against guest counters, displayed pixels and USB in q35/KVM."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import zlib

HERE = Path(__file__).resolve().parent
# Load a private copy of the common guest driver. Keep its launch and replay
# machinery and specialize only the scenario and fields requested from the ABI.
spec = importlib.util.spec_from_file_location('taskman_guest', HERE / 'test-taskman-live.py')
guest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guest)
BASE, POWER, KEYS = guest.BASE, guest.POWER, guest.KEYS
check, sha, save, read_json = guest.check, guest.sha, guest.save, guest.read_json
SCRIPTS = (*guest.SCRIPTS, Path(__file__).name)
ROLES = {'quiet': 1024, 'loaded': 1024, 'low-ram': 256}
LIVE = [0, 0, 64, 64, 192, 192, 128, 128, 0, 0]
BLOCKS = [0, 0, 1, 1, 2, 2, 1, 1, 0, 0]
RAM = ('total', 'used', 'free', 'reserved', 'cached', 'dma')
PREFIX = '[TASKMANTEST][LIVE_'
UI = 'taskman_ui_context_t'
SNAP = 'task_snapshot_t'
SAMPLE = 'task_cpu_sample_t'
MASK = (1 << 64) - 1


def extend(kind, names):
    fields = guest.LAYOUTS.get(kind, '').split() + names.split()
    guest.LAYOUTS[kind] = ' '.join(dict.fromkeys(fields))


extend(UI, 'model.samples model.workspace model.workspace_bytes model.reallocations model.capacity '
           'model.heap.live_bytes model.heap.reserved_bytes model.interval_ns model.pending_bytes '
           'model.heap_valid model.ram_valid model.memory_partial ' +
           ' '.join('model.ram.' + name + '_bytes' for name in RAM))
extend(SNAP, 'kernel_mem_est_bytes kernel_stack_bytes kernel_ctx_bytes_est')
extend(SAMPLE, 'live_bytes peak_bytes delta_bytes memory_valid delta_valid')
extend('taskman_stats_t', 'visual_workspace_allocations visual_workspace_frees visual_workspace_failures '
                          'model_allocation_failures model_live')


def size(n):
    """Display as binary units with the guest's truncated first decimal."""
    div = 1
    for suffix in ('B', 'KiB', 'MiB', 'GiB', 'TiB', 'PiB', 'EiB'):
        q, r = divmod(n, div)
        if q < 1024:
            return str(q) + (f'.{10*r//div}' if r else '') + suffix
        div *= 1024
    raise ValueError('size out of range')


def record(text, kind):
    tag = PREFIX + kind + '] '
    matches = [line[len(tag):] for line in text.splitlines() if line.startswith(tag)]
    check(len(matches) == 1, 'missing or duplicate ' + kind)
    fields = matches[0].split(' ')
    values = {k: int(v) for k, v in (f.split('=') for f in fields)}
    check(' '.join(f'{k}={v}' for k, v in values.items()) == matches[0], 'malformed ' + kind)
    return values


def retirement(text, participants):
    """Require a complete matching four-CPU retirement for each fixture stack."""
    rows = []
    for line in text.splitlines():
        if not line.startswith(('[STACK_GUARD][ALLOC]', '[STACK_GUARD][RETIRE]')):
            continue
        body, sep, crc = line.rpartition(' crc=')
        check(sep and crc == f'{zlib.crc32(body.encode()):08x}', 'stack CRC')
        pairs = dict(piece.split('=') for piece in body.split()[1:])
        check(pairs['bytes'] == '16384' and pairs['requested'] == pairs['acknowledged'] == 'f'
              and pairs['status'] == 'COMPLETE', 'stack acknowledgement')
        key = tuple(pairs[k] for k in ('slot', 'generation', 'base', 'physical', 'bytes'))
        rows.append((key, pairs, line))
    out = {}
    for name, task in participants.items():
        pid, gen = task['id'], task['lifecycle_generation']
        final = [(k, p, line) for k, p, line in rows if p.get('task') == str(pid)]
        check(len(final) == 1 and final[0][1]['lifecycle'] == str(gen), 'retirement identity')
        key, _, retire = final[0]
        initial = [line for k, p, line in rows if k == key and 'task' not in p]
        born = f'[TASK][CREATE] id={pid} name={name} '
        free = re.findall(rf'^\[REAPER\] FREE id={pid} generation=[1-9]\d* reason=NORMAL stack_bytes=16384$',
                          text, re.M)
        check(len(initial) == len(free) == text.count(born) == 1 and
              text.index(initial[0]) < text.index(born) < text.index(free[0]) < text.index(retire) <
              text.index('[TASKMANTEST][LIVE] PASS'), 'stack lifetime')
        out[name] = [pid, gen, *key]
    return out


class MemoryTrial(guest.Trial):
    def account(self, label, task):
        """Read the allocator's actual counters without using its lookup function."""
        base, length = self.sym['g_heap_accounts']
        check(length == 4096 * 64, 'account table size')
        pid, generation = task['id'], task['lifecycle_generation']
        first = ((pid + 3*generation) * 11400714819323198485 & MASK) >> 52
        count = min(32, 4096 - first)
        data = self.read(label, base + first*64, count*64)
        if count < 32:
            data += self.read(label + '-wrap', base, (32-count)*64)
        matches = [(i, *row) for i, row in enumerate(struct.iter_unpack('<6Q16x', data))
                   if row[1:3] == (pid, generation)]
        check(len(matches) == 1, 'account not found')
        i, refs, _, _, live, peak, seq = matches[0]
        check(not seq % 2 and (first+i) % 4096, 'unstable account')
        return dict(index=i, refs=refs, live=live, peak=peak, sequence=seq)

    def global_memory(self, label, state):
        def value(name):
            return guest.u64(self.variable(label + '-' + name, 'g_' + name, 8))
        total, managed = value('ram_bytes'), value('managed_frames')
        free, dma = value('free_frames'), value('dma_frames')
        lanes = guest.u32(self.variable(label + '-lanes', 'g_frame_lane_limit', 4))
        check(0 <= lanes <= 4, 'invalid page cache lane count')
        raw = self.read(label + '-page-cache', self.sym['g_frame_lanes'][0], 4 * 128)
        cached = sum((key & 15) == 2 for key, _ in struct.iter_unpack('<QQ', raw[:lanes*128]))
        available = 4096 * (free + cached)
        actual = dict(total=total, used=total-available, free=available, reserved=total-4096*managed,
                      cached=4096*cached, dma=4096*dma)
        target = ROLES[self.folder.name] * 1024**2
        if self.folder.name == 'low-ram':
            check(available < 64 * 1024**2, 'low memory not observed')
        check(target - 16 * 1024**2 < total <= target and not total % 4096 and 0 <= actual['cached'] <= available < total and
              0 <= actual['reserved'] + actual['dma'] <= actual['used'], 'page accounting')
        if state['model.ram_valid']:
            check(all(state[f'model.ram.{key}_bytes'] == n for key, n in actual.items()),
                  'physical memory changed between model and readback')
        pending = value('pending_release_bytes')
        reserved = value('heap_total_bytes')
        check(pending == state['model.pending_bytes'] == 0 and
              (not state['model.heap_valid'] or
               state['model.heap.live_bytes'] <= state['model.heap.reserved_bytes'] == reserved),
              'invalid pending or heap')
        return actual

    def panel(self, label, start, top, rows):
        check(0 <= top < top + rows <= 125 and start + top + rows <= 2000, 'panel bounds')
        cells = self.fetch(label + '-cells', self.history + (start + top)*512*12, rows*512*12)
        fb = self.fetch(label + '-gop', 0x80000000 + (20 + top*16)*8192, rows*16*8192, True)
        return cells, fb

    def observe(self, number, serial):
        label = f'frame{number:02}'
        self.call('stop')
        check(self.call('query-status')['status'] == 'paused', 'stop not confirmed')
        check(guest.u32(self.variable(label+'-batch', 'g_console_batch', 4)) == 1, 'unfinished render')
        ui = self.typed('modal_ui_runtime_t', self.variable(label+'-ui', 'g_ui'))['active_context']
        context = self.object(label+'-ctx', 'modal_ui_context_t', ui)
        check(context['name'] == 'taskman-ui' and context['entry_started'] and
              not context['entry_completed'] and context['context_state'] == 4, 'inactive UI')
        state = self.object(label+'-model', UI, context['user_ctx'])
        n = state['model.count']
        check(state['full_frames'] == number and 2 < n == state['model.total'] <= 26 and
              state['layout.region_width'] == 251 and state['layout.region_height'] == 125 and
              state['layout.region_x'] == state['layout.region_y'] == 0, 'frame or geometry')

        def array(suffix, pointer, kind):
            stride = self.layout[kind]['size'][1]
            raw = self.read(label + suffix, state[pointer], n*stride)
            return [self.typed(kind, raw[i:i+stride]) for i in range(0, len(raw), stride)]

        tasks = array('-tasks', 'model.tasks', SNAP)
        samples = array('-samples', 'model.samples', SAMPLE)
        for sample in samples:
            if sample['delta_bytes'] >> 63:
                sample['delta_bytes'] -= 1 << 64
        owners = {task['name']: task for task in tasks}
        check(all((owners[k]['id'], owners[k]['lifecycle_generation']) == pair
                  for k, pair in self.identities.items()), 'old task generation')
        source = {name: self.account(label+'-'+name, owners[name]) for name in ('mem-grow', 'mem-ctrl')}
        ram = self.global_memory(label, state)
        start = guest.u32(self.variable(label+'-start', 'g_view_start_line', 4))
        head = self.panel(label+'-table', start, 0, 4+n)
        tail = self.panel(label+'-tail', start, 119, 6)
        if number == 5:
            check(self.call('screendump', dict(filename='peak.png', format='png')) == {}, 'PNG capture')
        self.call('cont')
        lines, colors = guest.pixels(head[0], head[1], self.font, 251, 2048, 4+n)
        footer, _ = guest.pixels(tail[0], tail[1], self.font, 251, 2048, 6)
        if number == 5:
            guest.screenshot(self.folder/'peak.png', head[1], 0)
            guest.screenshot(self.folder/'peak.png', tail[1], 119)
        self.validate(number, state, tasks, samples, source, ram, lines, colors, footer, serial)
        view = '\n'.join(lines + footer) + '\n'
        if self.proc:
            (self.folder/(label+'.txt')).write_text(view)
        else:
            check((self.folder/(label+'.txt')).read_text() == view, 'changed text')
        self.record['frames'][label] = dict(state=state, tasks=tasks, samples=samples, source=source, ram=ram,
                                            serial=serial, summary=footer[0].strip(), detail=footer[1].strip(),
                                            pixels=(n+10)*251*8*16)

    def validate(self, frame, state, tasks, samples, source, ram, lines, colors, tail, serial):
        step = (frame - 1) // 2
        stamp = state['model.sample_time_ns']
        n = len(tasks)
        check(guest.compact(lines[0]) == 'HobbyOS TASKMAN V2 WIDE | 750 ms | Page 1/1' and
              guest.compact(lines[3]).endswith('|KILL LIVE|NAME'), 'missing title or live column')
        check(0 < stamp <= state['last_full_frame_ns'] and state['refresh_ms'] == 750 and
              state['nav.first_visible'] == 0 and state['nav.last_visible'] == n-1 and
              not any(state[k] for k in ('model.truncated', 'model.allocation_failed', 'model.capture_stale',
                                          'inputs', 'fallback_frames', 'render_failures')), 'incomplete model')
        fixed = self.layout['task_t']['size'][1] + 16384
        live = LIVE[frame-1] * 1024
        peak = max(LIVE[:frame]) * 1024
        delta = live - LIVE[frame-2]*1024 if frame > 1 else 0
        jobs = serial['jobs']
        check(serial == dict(frame=frame, step=step, sample_ns=stamp, fixed=fixed, live=live, peak=peak,
                             delta_valid=int(frame > 1), delta=delta, source_live=live, source_peak=peak,
                             control_fixed=fixed, control_live=0, control_peak=0, control_source_live=0,
                             control_source_peak=0, jobs=jobs), 'serial frame counters')
        if not self.loaded:
            check(not jobs, 'unexpected load')
        interval = state['model.interval_ns']
        if frame == 1:
            self.sampling_grid(state, None)
            check(not interval, 'uninitialized baseline')
        else:
            previous = self.record['frames'][f'frame{frame-1:02}']
            prior = previous['state']
            self.sampling_grid(state, prior)
            check(interval == stamp-prior['model.sample_time_ns'] and interval >= 749_000_000,
                  'refresh interval')
            check(not self.loaded or jobs > previous['serial']['jobs'], 'load stalled')
            for k in ('tasks', 'samples', 'workspace', 'workspace_bytes', 'reallocations', 'capacity',
                      'count', 'registry_generation'):
                check(state['model.'+k] == prior['model.'+k], 'monitor grew or tasks changed')
            check([(t['id'], t['lifecycle_generation']) for t in tasks] ==
                  [(t['id'], t['lifecycle_generation']) for t in previous['tasks']], 'identity changed')
            self_index = next(i for i, t in enumerate(tasks) if t['name'] == 'taskman-ui')
            check(samples[self_index]['memory_valid'] and samples[self_index]['delta_valid'] and
                  not samples[self_index]['delta_bytes'] and
                  samples[self_index]['live_bytes'] == previous['samples'][self_index]['live_bytes'] and
                  samples[self_index]['peak_bytes'] == previous['samples'][self_index]['peak_bytes'],
                  'monitor allocation counters changed')

        tasks_by_name = {t['name']: i for i, t in enumerate(tasks)}
        check(len(tasks_by_name) == n and [t['id'] for t in tasks] == sorted({t['id'] for t in tasks})
              and ('mem-load' in tasks_by_name) == self.loaded, 'task inventory')
        for actor, name in enumerate(('mem-grow', 'mem-ctrl')):
            i = tasks_by_name[name]
            t, sample, account = tasks[i], samples[i], source[name]
            ident = (t['id'], t['lifecycle_generation'])
            check(self.identities[name] == ident and t['allowed_count'] == 1 and t['first_allowed_cpu'] == actor
                  and t['kernel_mem_est_bytes'] == fixed and t['kernel_stack_bytes'] == 16384 and
                  t['kernel_ctx_bytes_est'] == 0, 'wrong owner, CPU or fixed cost')
            used, high, change, blocks = (0, 0, 0, 0) if actor else (live, peak, delta, BLOCKS[frame-1])
            check(sample['memory_valid'] and sample['delta_valid'] == (frame > 1) and
                  sample['delta_bytes'] == change and sample['live_bytes'] == account['live'] == used and
                  sample['peak_bytes'] == account['peak'] == high and account['refs'] == blocks+1,
                  name + ' allocation counter or reference mismatch')
            row = lines[4+i]
            fields = row[1:].split('|')
            check(row[0] == (' ' if actor else '>') and len(fields) == 6 and
                  fields[0].split() == [str(t['id']), 'Sys'] and fields[4].split()[-1] == size(used) and
                  fields[5].strip() == name and set(colors[4+i]) == {0xff000022 if actor else 0xff245a8d},
                  name + ' visible row')
        owner = tasks_by_name['mem-grow']
        pid, generation = self.identities['mem-grow']
        check(state['nav.selected_index'] == owner and state['nav.selected_id'] == pid and
              state['nav.selected_generation'] == generation and
              guest.compact(tail[-2]) == f'Selected PID {pid} mem-grow Page 1/1 | Showing 1-{n}/{n}',
              'selection mismatch')
        generation_line = re.fullmatch(r'Last run .+ \| Sample (\d+)ms old \| Gen (\d+)( \| CHANGED)?',
                                       guest.compact(tail[-3]))
        check(generation_line and int(generation_line[2]) == generation and
              int(generation_line[1]) <= (state['last_full_frame_ns'] - stamp)//1000000, 'generation or age')
        ram_line = 'RAM used ' + size(ram['used'])
        for key in ('free', 'reserved', 'cached', 'dma'):
            ram_line += ' | ' + ('DMA' if key == 'dma' else key.capitalize()) + ' ' + size(ram[key])
        heap_live = state['model.heap.live_bytes']
        heap_line = size(heap_live) + '/' + size(state['model.heap.reserved_bytes'])
        if state['model.heap_valid']:
            check(heap_live >= live + samples[tasks_by_name['taskman-ui']]['live_bytes'], 'missing heap usage')
        summary = (ram_line if state['model.ram_valid'] else 'RAM used ?') + ' | Heap live/reserved '
        summary += (heap_line if state['model.heap_valid'] else '?') + ' | Reap pending 0B'
        sign = '-' if delta < 0 else '+' if delta > 0 else ''
        difference = '-' if frame == 1 else sign + size(abs(delta))
        detail = f'Fixed {size(fixed)} | Live {size(live)} | Delta {difference} | Peak {size(peak)}'
        if interval:
            detail += f' | Interval {interval//1000000} ms'
        check(state['model.memory_partial'] == any(not s['memory_valid'] for s in samples),
              'memory validity mismatch')
        if state['model.memory_partial'] or not state['model.ram_valid'] or not state['model.heap_valid']:
            detail += ' PARTIAL'
        check(guest.compact(tail[0]) == summary, 'wrong summary ' + guest.compact(tail[0]))
        check(guest.compact(tail[1]) == detail, 'wrong detail ' + guest.compact(tail[1]))

    def run(self):
        self.loaded = self.folder.name != 'quiet'
        check(self.folder.name in ROLES and not self.production, 'requires SELFTEST')
        self.call('qmp_capabilities')
        check(self.call('query-uuid')['UUID'] == self.info['uuid'], 'guest identity')
        BASE['Trial'].disk(self, 'cold', 'cold')
        self.call('cont')
        BASE['Trial'].boot(self)
        BASE['Trial'].disk(self, 'loaded', 'loaded')
        BASE['Trial'].hardware(self, 'before')
        self.type(0, 'taskmantest live' + (' load' if self.loaded else ''))
        text = self.wait(re.escape(KEYS['TASKMAN']))
        start = record(text, 'BEGIN')
        self.identities = {'mem-grow': (start['owner'], start['generation']),
                           'mem-ctrl': (start['control'], start['control_generation'])}
        check(start['load'] == self.loaded and start['refresh_ms'] == 750 and len(start) == 6,
              'incorrect command')
        self.route = 2
        # A growing UART file can temporarily end inside the job count.
        # Only LF certifies the final digit, including on the replay path.
        for i in range(1, 11):
            text = self.wait(r'^\[TASKMANTEST\]\[LIVE_FRAME\] frame=' + str(i) + r' .* jobs=\d+\n')
            serial = record('\n'.join(s for s in text.splitlines() if f' frame={i} ' in s), 'FRAME')
            self.observe(i, serial)
        self.wait(r'^\[TASKMANTEST\]\[LIVE_READY\] frames=10 key=ESC$')
        self.tap(0, 'esc')
        text = self.wait(r'^\[TASKMANTEST\]\[LIVE\] PASS .* free_inflight=0$')
        final = re.findall(r'^\[TASKMANTEST\]\[LIVE\] PASS load=(\d) frames=10 owner_cpu=0 control_cpu=1 '
                           r'jobs=(\d+) retired=(\d+) free_inflight=0$', text, re.M)
        check(len(final) == 1 and int(final[0][0]) == self.loaded and int(final[0][2]) == 3+self.loaded and
              int(final[0][1]) >= serial['jobs'] and bool(int(final[0][1])) == self.loaded, 'terminal receipt')
        names = set(self.identities) | {'taskman-ui'} | ({'mem-load'} if self.loaded else set())
        participants = {t['name']: t for t in self.record['frames']['frame10']['tasks'] if t['name'] in names}
        check(participants.keys() == names, 'missing participant')
        self.record['retired'] = retirement(text, participants)
        self.record['stats'] = self.typed('taskman_stats_t', self.variable('stats', 'g_taskman_stats'))
        self.completed('shell-return')
        self.route = 3
        self.type(0, 'cpu')
        self.wait(KEYS['CPU'])
        self.completed('cpu')
        self.type(0, 'mem')
        self.wait(POWER['MEM'])
        self.completed('memory')
        for name in ('keyboard', 'default', 'modal'):
            self.queue(name, name)
        BASE['Trial'].hardware(self, 'after')
        BASE['Trial'].disk(self, 'after', 'retained')
        check(self.call('query-status')['status'] == 'running', 'inactive guest')
        self.call('quit')
        return self.record


guest.Trial = MemoryTrial


def replay(folder, trace, changes=None):
    q = guest.monitor(trace, (folder/'console.log').stat().st_size)
    trial = MemoryTrial(folder, False, q, changes=changes)
    observed = trial.run()
    check(len(q.cuts) == 10 and len(q.calls) == q.seq and q.events == ['RESUME', 'SHUTDOWN'],
          'QMP session incomplete')
    text = POWER['decode'](trial.text)
    check(not re.search(KEYS['FATAL'], text) and text.endswith('\n') and
          all(text.count(marker) == 1 for marker in ('[KERNEL] ENTRY OK', '[KERNEL] Entering Main Loop.',
              '[MODAL] session_begin OK', '[MODAL] session_end OK', KEYS['TASKMAN'],
              '[TASKMANTEST][LIVE_READY]', '[TASKMANTEST][LIVE] PASS')) and
          text.count('[TASKMANTEST]') == 13 and text.count('[TASKMANTEST][LIVE_FRAME]') == 10,
          'modal lifecycle or boot failure')
    opening = {task['name']: task for task in observed['frames']['frame01']['tasks']}
    shell, ui = opening['shell-thread'], opening['taskman-ui']
    owners = re.findall(r'^\[TASKMAN\]\[OWNER\] shell_id=(\d+) ui_id=(\d+) distinct=1$', text, re.M)
    check(owners == [(str(shell['id']), str(ui['id']))] and shell['id'] != ui['id'] and
          shell['state'] == 2 and shell['wait_active'] and ui['on_cpu'], 'unrelated modal owner')
    after = text.split('[TASKMANTEST][LIVE] PASS')[1]
    check(len(re.findall(r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ', after, re.M)) == 1 and
          re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', after, re.M) == list('0123') and
          len(re.findall(POWER['MEM'], after, re.M)) == 1, 'shell did not resume')
    expected = dict.fromkeys(observed['stats'], 0)
    expected.update(sessions=1, frames=10, full_frames=10, inputs=1, last_session_full_frames=10,
                    visual_workspace_allocations=1, visual_workspace_frees=1,
                    last_selected_id=trial.identities['mem-grow'][0])
    check(expected == observed['stats'], 'incomplete session cleanup')
    frames = list(observed['frames'].values())
    # Timer nodes and the background worker can change the heap between
    # samples. Demand the correct ordering of all five observed levels, while
    # the isolated per-task allocation counters must match byte for byte.
    levels = []
    for first in range(0, 10, 2):
        pair = [item['state'] for item in frames[first:first+2]]
        level = [state['model.heap.live_bytes'] for state in pair if state['model.heap_valid']]
        check(level and any(state['model.ram_valid'] for state in pair), 'missing global observations')
        levels.append(level)
    zero, small, peak, large, final = levels
    check(max(zero + final) < min(small) and max(small) < min(large) and max(large) < min(peak),
          'global heap did not track the workload')
    raw = trial.changes.get('keyboard.pcap', (folder/'keyboard.pcap').read_bytes())
    check(KEYS['packets'](raw) == [(trial.rings[0] + 16*i, 1, h) for i, h in enumerate(trial.hid[0])],
          'unmatched USB report or route')
    return observed, q.cuts


def controls(folder, trace, observed):
    """Challenge semantic checks before comparing saved hashes or receipts."""
    refused = {}
    layout = guest.get_layout(folder, False)
    first = observed['frames']['frame01']
    index = first['state']['nav.selected_index']

    def refuse(label, filename, offset):
        data = bytearray((folder/filename).read_bytes())
        data[offset] ^= 1
        try:
            replay(folder, trace, {filename: bytes(data)})
        except (RuntimeError, ValueError, struct.error) as exc:
            refused[label] = str(exc)
            return
        raise RuntimeError('accepted bad evidence ' + label)

    def flip(label, name, offset, frame=1):
        refuse(label, f'samples/frame{frame:02}-{name}.bin', offset)

    flip('wrong live pixel', 'tail-gop', 16*8192 + 20*4)
    flip('wrong row glyph', 'table-cells', (4+index)*512*12)
    flip('wrong generation', 'tasks', index*layout[SNAP]['size'][1] + layout[SNAP]['lifecycle_generation'][0])
    flip('replaced workspace', 'model', layout[UI]['model.workspace'][0], 2)
    flip('wrong RAM', 'ram_bytes', 1)
    flip('wrong RAM validity', 'model', layout[UI]['model.ram_valid'][0])
    flip('wrong selection', 'model', layout[UI]['nav.selected_id'][0])
    flip('shifted sample deadline', 'model', layout[UI]['next_sample_ms'][0], 2)
    flip('wrong modal route', 'model', layout[UI]['route_generation'][0])
    flip('wrong delta', 'samples', index*layout[SAMPLE]['size'][1]+layout[SAMPLE]['delta_bytes'][0], 3)
    flip('missing returned bytes', 'mem-grow', first['source']['mem-grow']['index']*64+24, 7)
    flip('lost peak', 'mem-grow', first['source']['mem-grow']['index']*64+32, 9)
    flip('wrong control', 'mem-ctrl', first['source']['mem-ctrl']['index']*64+24)
    log = (folder/'console.log').read_bytes()
    refuse('wrong reported peak', 'console.log', log.index(b'peak=196608') + 10)
    refuse('wrong stack CRC', 'console.log', log.rindex(b' crc=') + 5)
    refuse('wrong shell owner', 'console.log', log.index(b'shell_id=', log.index(b'[TASKMAN][OWNER]')) + 9)
    refuse('missing cleanup', 'samples/stats.bin', layout['taskman_stats_t']['visual_workspace_live'][0])
    return refused


def verify(folder, image):
    process = read_json(folder/'process.json')
    launch = read_json(folder/'launch.json')
    inputs = launch['inputs']
    check(not process['forced'] and not process['exit'] and not (folder/'qemu.log').read_bytes(),
          'unclean exit')
    expected = BASE['command']('control', launch['uuid'], launch['code'])
    expected[expected.index('-m')+1] = f'{ROLES[folder.name]}M'
    check(launch['command'] == expected and
          sha(folder/'disk.img') == inputs['disk.img'] == image, 'guest identity')
    for path, name in (('::/kernel.elf', 'kernel.elf'), ('::/EFI/BOOT/BOOTX64.EFI', 'BOOTX64.EFI'),
                       ('::/EFI/fonts/zap-light16.psf', 'font.psf')):
        data = subprocess.check_output(['mtype', '-i', folder/'disk.img', path], timeout=10)
        check(data == (folder/name).read_bytes() and inputs[name] == sha(folder/name), 'media ' + name)
    symbols = subprocess.check_output(['nm', '-S', '--defined-only', folder/'kernel.elf'], timeout=10)
    check(symbols == (folder/'symbols.txt').read_bytes() and b' T taskmantest_live_frame\n' in symbols,
          'unexpected kernel')
    rows = [json.loads(line) for line in (folder/'qmp.jsonl').read_text().splitlines()]
    check(rows[-1]['ns'] <= process['elapsed_ns'] <= 145 * guest.NS, 'process timing')
    observed, cuts = replay(folder, rows)
    check(read_json(folder/'observed.json') == observed, 'observations differ on replay')
    refused = controls(folder, rows, observed)
    frames = list(observed['frames'].values())
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*')) if p.is_file()}
    return dict(cuts_ns=cuts, pixels=sum(f['pixels'] for f in frames), refused=refused, hashes=hashes,
                events=observed['events'], stats=observed['stats'], retired=observed['retired'],
                steps=[dict(**f['serial'], detail=f['detail'], summary=f['summary']) for f in frames])


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, help='SELFTEST disk image in the matching build tree')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--replay', type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    scripts = {name: sha(HERE/name) for name in SCRIPTS}
    if args.replay:
        if args.image or args.output:
            parser.error('use --replay on its own')
        root = args.replay.resolve(strict=True)
        saved = read_json(root/'receipt.json')
        image = saved['image']
        check(not (root/'refusal.json').exists(), 'refused campaign')
    else:
        if not args.image or not args.image.is_file() or not args.output:
            parser.error('provide --image and a new --output directory')
        root = args.output.resolve()
        check(not root.is_relative_to(HERE.parent), 'use an evidence directory outside the project')
        root.mkdir(parents=True)
        image = sha(args.image)
        save(root/'inputs.json', dict(image=image, scripts=scripts))
    results = {}
    try:
        check(read_json(root/'inputs.json') == dict(image=image, scripts=scripts), 'inputs changed')
        for role in ROLES:
            if not args.replay:
                guest.launch(root/role, False, args.image.resolve(), args.firmware.resolve(strict=True),
                             args.image.resolve().parent, ROLES[role])
            result = results[role] = verify(root/role, image)
            print(role, 'frames=10', 'retired='+str(len(result['retired'])), 'pixels='+str(result['pixels']),
                  'refused='+str(len(result['refused'])), flush=True)
        check((args.replay or sha(args.image) == image) and all(sha(HERE/name) == scripts[name] for name in scripts),
              'script or image changed')
        receipt = dict(status='PASS_TASKMAN_MEMORY', image=image, scripts=scripts, results=results)
        if args.replay:
            check(saved == receipt, 'changed evidence')
        else:
            save(root/'receipt.json', receipt)
    except Exception as exc:
        if not args.replay:
            save(root/'refusal.json', dict(status='REFUSED', error=str(exc)))
        raise
    print('REPLAY' if args.replay else 'COLLECT', receipt['status'], sha(root/'receipt.json'))


if __name__ == '__main__':
    main()
