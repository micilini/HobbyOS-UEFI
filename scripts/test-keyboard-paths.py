#!/usr/bin/env python3
"""Exercise the real keyboard routes in isolated q35 guests and replay raw QMP and USB captures."""
import argparse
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

HERE = Path(__file__).resolve().parent
POWER = runpy.run_path(str(HERE / 'test-platform-power.py'))
BOOT = POWER['BOOT']
check, save, sha = POWER['check'], POWER['save'], POWER['sha']
NS = 1_000_000_000
ROLES = ('hub', 'dual', 'ps2')
CONNECTIONS = (0, 2, 4, 6, 8)
LAST = CONNECTIONS[-1]
OLD = {
    'disk.img': '1b4829db6677480daaf3191c8c9e99656ac72d2f0bd99638375a53bf3753ab39',
    'kernel.elf': '35f8e3b37d5d68aff5ba6234200fd390a1f1bbfba2197ee2b8d8e5e7745fb428',
    'BOOTX64.EFI': '1ade4b849e01c948d69aaad0a7f3af4f3bb191204c6e6b62a55eb98fca2ff846',
}
HID = {x: i + 4 for i, x in enumerate('abcdefghijklmnopqrstuvwxyz')}
HID.update({x: i + 30 for i, x in enumerate('1234567890')})
HID.update(ret=40, esc=41, spc=44, caps_lock=57, home=74, pgup=75, end=77, pgdn=78, right=79, left=80)
SPECIAL = dict(left=241, right=242, pgup=245, pgdn=246, home=247, end=248)
CPU = r'^\[CPU_TOPOLOGY\]\[CPU\] .* slot=3 .* llc_index=\d+$'
TASKMAN = '[TASKMAN][OWNER_STATE] shell=BLOCKED session=ACTIVE'
FATAL = POWER['FATAL'] + r'|\[USB_DRIVER_RETRY\]|\[ASSERT\]|USB service unavailable|storage retained'
STATS = ('usb_attaches usb_detaches usb_reports usb_invalid usb_stale usb_events usb_repeats '
         'usb_drops ps2_bytes ps2_invalid ps2_events ps2_repeats ps2_drops').split()


def keyboard(role, index):
    """k2 replaces k0 at the same port. Video IDs address distinct QEMU input handlers."""
    i = index % 2
    return dict(driver='usb-kbd', id=f'k{index}', display=f'video{i}', pcap=f'k{index}.pcap',
                bus='hc0.0' if role == 'hub' else f'hc{i}.0',
                port=f'1.{i + 1}' if role == 'hub' else '1')


def command(role, ident, code):
    ps2 = role == 'ps2'
    argv = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=' + ('on' if ps2 else 'off'),
            '-cpu', 'host', '-smp', '4', '-m', '1024M', '-S', '-uuid', ident, '-net', 'none',
            '-vga', 'none', '-display', 'none', '-monitor', 'none', '-qmp', 'unix:qmp,server=on,wait=off',
            '-serial', 'file:console.log', '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd', '-drive', 'format=raw,file=disk.img',
            '-device', 'VGA,id=video0,addr=1']
    if not ps2:
        argv += ['-device', 'secondary-vga,id=video1,addr=4',
                 '-device', 'qemu-xhci,id=hc0,addr=2,p2=1,p3=0']
        argv += ['-device', 'usb-hub,id=hub,ports=2,bus=hc0.0,port=1,pcap=hub.pcap'
                 if role == 'hub' else 'qemu-xhci,id=hc1,addr=3,p2=1,p3=0']
        for i in range(2):
            args = keyboard(role, i)
            driver = args.pop('driver')
            argv += ['-device', driver + ''.join(f',{k}={v}' for k, v in args.items())]
    return argv


def packets(raw):
    """Parse QEMU's USB memory-mapped PCAP. Only successful interrupt IN completions carry input."""
    check(raw[:8] == bytes.fromhex('d4c3b2a102000400') and
          struct.unpack_from('<I', raw, 20)[0] == 220, 'USB PCAP header')
    pos, events = 24, []
    while pos < len(raw):
        _, _, size, total = struct.unpack_from('<IIII', raw, pos)
        pos += 16
        check(total == size and size >= 64 and pos + size <= len(raw), 'USB packet length')
        data = raw[pos:pos + size]
        pos += size
        if data[8:11] == b'C\x01\x81':
            check(size == 72 and struct.unpack_from('<iII', data, 28) == (0, 8, 72), 'USB completion')
            events.append((struct.unpack_from('<Q', data)[0], data[11], data[64:]))
    return events


def symbols(data):
    result = {}
    for line in data.decode('ascii').splitlines():
        words = line.split()
        if len(words) == 4 and words[2] in ('b', 'B', 'd', 'D'):
            result[words[3]] = (int(words[0], 16), int(words[1], 16))
    check(not re.search(rb' (?:serial_console_|serial_workload_control_|serial_proof_control_)', data),
          'serial input enabled')
    return result


def u32(data, offset=0):
    return struct.unpack_from('<I', data, offset)[0]


def u64(data, offset=0):
    return struct.unpack_from('<Q', data, offset)[0]


class Replay:
    """Match every request, response, read address and terminal event to the same exercise."""
    def __init__(self, rows, length):
        self.seq = 0
        self.calls = []
        events = []
        pending = None
        ns = serial = 0
        for n, row in enumerate(rows):
            msg = json.loads(row['wire'])
            check(ns <= row['ns'] <= 140 * NS and serial <= row['serial'] <= length, 'trace order')
            ns, serial = row['ns'], row['serial']
            if n == 0:
                check(row['direction'] == 'rx' and 'QMP' in msg, 'greeting')
            elif row['direction'] == 'tx':
                check(pending is None and msg['id'] == len(self.calls) + 1, 'QMP ID')
                pending = msg, serial, ns
            elif 'event' in msg:
                name = msg['event']
                if name != 'RTC_CHANGE':
                    check(name in ('RESUME', 'DEVICE_DELETED', 'SHUTDOWN'), 'unexpected guest transition')
                    events.append(msg['data']['device'] if name == 'DEVICE_DELETED' else name)
                if name == 'SHUTDOWN':
                    check(msg['data'] == dict(guest=False, reason='host-qmp-quit') and
                          serial == length and pending and pending[0]['execute'] == 'quit',
                          'unexpected shutdown')
            else:
                check(row['direction'] == 'rx' and pending and msg.get('id') == pending[0]['id'] and
                      'return' in msg, 'missing QMP reply')
                self.calls.append((*pending, msg['return']))
                pending = None
        check(not pending and serial == length, 'QMP incomplete')
        self.events = events

    def call(self, op, args=None, deadline=None):
        action, _, _, answer = self.calls[self.seq]
        self.seq += 1
        want = dict(execute=op, id=self.seq)
        if args is not None:
            want['arguments'] = args
        check(action == want, f'unexpected QMP action {self.seq}: {action}')
        return answer

    def complete(self, ps2):
        check(len(self.calls) == self.seq and self.events ==
              ['RESUME'] + ([] if ps2 else [f'k{i}' for i in CONNECTIONS[:-1]]) + ['SHUTDOWN'], 'unexpected VM events')


class Trial:
    def __init__(self, folder, role, old, monitor, proc=None, changes=None):
        self.folder, self.role, self.old = folder, role, old
        self.q, self.proc, self.changes = monitor, proc, changes or {}
        self.deadline = monitor.start + 135 * NS if proc else 0
        self.ps2, self.hub = role == 'ps2', role == 'hub'
        names = (folder / 'symbols.txt').read_bytes()
        self.sym = symbols(names)
        self.taskman_v2 = b' T scheduler_snapshot_buffered' in names
        self.memory_panel = b' T taskman_memory_lines' in names
        self.production = b' T selftest_run_all\n' not in names
        check(self.production == (b' T cmd_taskdiag\n' not in names), 'mixed SELFTEST profile')
        self.record = dict(shell={}, taskman={}, ports={}, repeats={}, bindings={},
                           profile='production' if self.production else 'laboratory')
        self.text = (folder / 'console.log').read_bytes() if not proc else None
        if 'console.log' in self.changes:
            self.text = self.changes['console.log']
        self.down = {i: set() for i in (*CONNECTIONS, 1)}
        self.hid = {i: [] for i in self.down}
        self.banks = {}
        self.expected = []
        self.route = 1
        self.ps2_bytes = 0
        self.rings = {}
        self.seen = set()

    def pause(self, seconds):
        if self.proc:
            time.sleep(seconds)
        else:
            # Wall-clock waits are part of the observed test. The next request
            # must be no earlier than this delay after the previous request.
            n = self.q.seq
            check(self.q.calls[n][2] - self.q.calls[n - 1][2] >= int(seconds * NS), 'short dwell')

    def call(self, op, args=None):
        if self.proc:
            check(self.proc.poll() is None, 'guest exited early')
        return self.q.call(op, args, self.deadline)

    def wait(self, pattern, number=1):
        end = min(self.deadline, time.monotonic_ns() + (90 if pattern == POWER['READY'] else 10) * NS)
        while True:
            if self.proc:
                check(self.proc.poll() is None, 'guest lost')
                data = self.q.log.read_bytes() if self.q.log.exists() else b''
            else:
                data = self.text[:self.q.calls[self.q.seq][1]]
            text = POWER['decode'](data)
            check(not re.search(FATAL, text), 'unexpected guest error')
            if len(re.findall(pattern, text, re.M)) == number:
                return text
            check(self.proc and time.monotonic_ns() < end, 'expected ' + pattern)
            time.sleep(.04)

    def read(self, label, address, size, physical=False):
        check(label not in self.seen and 0 < size <= 32768, 'bad sample ' + label)
        self.seen.add(label)
        if physical:
            check(address >= 4096 and address + size <= 1 << 48, 'physical range')
        else:
            check(address >= 0xffff800000000000 and address + size < 1 << 64, 'virtual range')
        path = f'samples/{label}.bin'
        cmd = ('p' if physical else '') + f'memsave {address:#x} {size} {path}'
        check(self.call('human-monitor-command', {'command-line': cmd}) == '', 'readback ' + label)
        raw = self.changes[path] if path in self.changes else (self.folder / path).read_bytes()
        check(len(raw) == size, 'short ' + label)
        return raw

    def variable(self, label, name, size=None):
        addr, length = self.sym[name]
        check(size is None or size == length, 'ABI mismatch ' + name)
        return self.read(label, addr, length)

    def line(self, label, expected=None, pos=None, active=True, nav=-1):
        addr = self.sym['g_buffer'][0]
        check(self.sym['g_buffer'][1] == 256 and self.sym['g_len'] == (addr + 256, 4) and
              self.sym['g_pos'] == (addr + 260, 4) and self.sym['g_shell_active'] == (addr + 264, 1),
              'unexpected shell layout')
        data = self.read(label, addr, 265)
        length, cursor, running = struct.unpack_from('<IIB', data, 256)
        text = data[:256].split(b'\0')[0].decode('ascii')
        current = struct.unpack('<i', self.variable(label + '-nav', 'g_hist_nav', 4))[0]
        check(len(text) == length < 256 and current == nav and running == active and
              cursor == (length if pos is None else pos) and (expected is None or text == expected),
              f'{label} text={text!r} length={length} cursor={cursor} nav={current} active={running}')
        self.record['shell'][label] = dict(text=text, cursor=cursor, nav=current, active=active)
        return text

    def origin(self, device):
        if self.ps2:
            return 1, 0, 0, 1
        index = device % 2
        return 2, 0 if self.hub else index, 2 + index if self.hub else 1, 1 + device // 2

    def event(self, device, key, value, repeated=False, modifiers=0):
        source, hc, slot, generation = self.origin(device)
        self.expected.append((self.route, struct.pack('<8BQ', int(key in SPECIAL), value, source,
                             hc, slot, modifiers, HID[key], int(repeated), generation)))

    def send(self, device, key, down, gap=.055):
        args = dict(events=[dict(type='key', data=dict(down=down, key=dict(type='qcode', data=key)))])
        if self.ps2:
            self.ps2_bytes += 1 + int(key in SPECIAL)
        else:
            args['device'] = 'video' + str(device % 2)
            keys = self.down[device]
            check((key in keys) != down, 'unexpected USB edge')
            # QEMU's translated E0 prefix emits the preceding report once
            # more before each navigation make and break.
            if key in SPECIAL:
                self.hid[device].append(self.hid[device][-1])
            (keys.add if down else keys.remove)(key)
            usages = [HID[k] for k in keys if k != 'shift']
            check(len(usages) <= 1, 'unexpected chord')
            self.hid[device].append(bytes([2 if 'shift' in keys else 0, 0] + usages).ljust(8, b'\0'))
        self.call('input-send-event', args)
        self.pause(gap)

    def tap(self, device, key, value=None, gap=.055, modifiers=0):
        self.send(device, key, True, gap)
        self.send(device, key, False, gap)
        if key == 'caps_lock':
            return
        if value is None:
            if key in SPECIAL:
                value = SPECIAL[key]
            else:
                value = ord({'ret': '\n', 'esc': '\x1b', 'spc': ' '}.get(key, key))
        self.event(device, key, value, modifiers=modifiers)

    def type(self, device, word, submit=True):
        for char in word:
            self.tap(device, 'spc' if char == ' ' else char)
        if submit:
            self.tap(device, 'ret')

    def completed(self, label):
        # A queued Enter can still leave the old command active. Serial
        # summaries can precede the end of the console batch as well.
        for n in range(30):
            ready = self.read(f'{label}-ready-{n}', self.sym['g_len'][0], 9)
            if ready == bytes(8) + b'\1':
                self.line(label, '')
                return
            self.pause(.10)
        raise RuntimeError('shell still busy after ' + label)

    def census(self, n):
        self.type(1, 'mem')
        self.wait(POWER['MEM'], n)
        self.type(1, 'cpu')
        self.wait(CPU, n)
        self.completed(f'census{n}')

    def topology(self, label, ids):
        # Match each path to QEMU's USB address and to the xHCI device context,
        # then to the particular TRBs observed on that keyboard's interrupt IN.
        info = self.call('human-monitor-command', {'command-line': 'info usb'})
        observed = re.findall(r'Device (\d+)\.(\d+), Port ([\d.]+), Speed (\d+) Mb/s, '
                              r'Product QEMU USB Keyboard, ID: k(\d+)', info)
        check(len(observed) == len(ids) and info.count('Product QEMU USB Hub') == int(self.hub),
              'wrong keyboard count')
        rings = {}
        for hc in range(1 if self.hub else 2):
            def read(key, addr, n):
                return self.read(f'{label}-hc{hc}-{key}', addr, n, True)
            pci = read('pci', 0xe0010000 + hc * 0x8000, 64)
            check(u32(pci) == 0x000d1b36 and pci[4] & 6 == 6, 'unexpected PCI function')
            base = u64(pci, 16) & ~15
            check(base == 0x7000000000 + (0x4000 if not self.hub and hc == 0 else 0), 'BAR')
            regs = read('regs', base, 128)
            check(regs[0] == 64 and u32(regs, 64) & 7 == 5 and not u32(regs, 68) & 1, 'inactive xHCI')
            stride = 64 if regs[16] & 4 else 32
            dcbaa = read('dcbaa', u64(regs, 112), 32)
            if ids == (1,) and hc == 0:
                retained = u64(dcbaa, 8 * self.origin(0)[2])
                check(bool(retained) == (self.old and not self.hub), 'unexpected slot retirement')
                self.record.setdefault('disconnected_contexts', []).append(retained)
            for i in ids:
                _, controller, slot, _ = self.origin(i)
                if controller != hc:
                    continue
                dev = keyboard(self.role, i)
                want = (str(hc), str(slot), dev['port'], '12' if self.hub else '480', str(i))
                check(observed.count(want) == 1, 'incorrect USB path ' + info)
                context = read(f'slot{slot}', u64(dcbaa, slot * 8), stride * 4)
                ep = context[stride * 3:]
                ring = u64(ep, 8) & ~4095
                check(context[6] == 1 and u32(context) & 0xfffff == (i % 2 + 1 if self.hub else 0)
                      and context[15] >> 3 == 3 and ep[0] & 7 == 1 and (ep[4] >> 3) & 7 == 7,
                      'slot not configured on interrupt IN')
                check(4096 <= ring < 1024 ** 3, 'DMA address')
                link = read(f'ring{slot}', ring + 255 * 16, 16)
                check(u64(link) == ring and u32(link, 12) >> 10 & 63 == 6, 'TRB link')
                check(self.rings.setdefault(i, ring) == ring, 'live keyboard moved')
                rings[i] = ring
                if not self.old:
                    self.pages(label, i, u64(dcbaa, slot * 8), u64(context, stride + 8) & ~4095,
                               ring, stride)
        check(len(set(rings.values())) == len(ids), 'shared keyboard ring')
        self.record['ports'][label] = {str(k): v for k, v in rings.items()}

    def pages(self, label, device, context, ep0, ring, stride):
        # This fixture uses coherent WB direct-mapped pages. Confirm the
        # physical pointers from the controller and from both input contexts.
        _, hc, slot, generation = self.origin(device)
        base, size = self.sym['slot_pages']
        check(size == 256 * 64 * 4, 'slot page layout')
        tag = f'{label}-k{device}'
        pages = self.read(tag + '-pages', base + (hc * 64 + slot) * 256, 256)
        bank = (generation - 1) % 2
        check(u32(pages, 228) == bank and pages[232:235] == bytes(3) and
              not any(pages[240:256]) and
              u32(pages, 224) == 0x3ff7, 'wrong activation bank ' + tag)
        for b in (0, 1):
            row = struct.unpack_from('<14Q', pages, 112 * b)
            key = f'{hc}-{slot}-{b}'
            if generation == 1 and b == 1:
                check(not any(row), 'premature second bank')
                continue
            values = [v - 0xffff800000000000 if v else 0 for v in row]
            check(not values[3] and len(set(values)) == 14 and
                  all(not v or 4096 <= v < 1024**3 and v % 4096 == 0 for v in values),
                  'invalid DMA bank ' + key)
            if key in self.banks:
                check(values == self.banks[key], 'DMA bank changed ' + key)
            else:
                check(not any((set(values) & set(old)) - {0} for old in self.banks.values()),
                      'DMA banks alias')
                self.banks[key] = values
            if b == bank:
                check((values[0], values[2], values[4]) == (context, ep0, ring), 'hardware bank mismatch')
                address = self.read(tag + '-address', values[1], stride * 3, True)
                endpoint = self.read(tag + '-endpoint', values[5], stride * 5, True)
                check(u32(address, 4) == 3 and u64(address, stride * 2 + 8) == ep0 + 1 and
                      u32(endpoint, 4) == 9 and u64(endpoint, stride * 4 + 8) == ring + 1,
                      'input contexts disagree with device')
                trbs = self.read(tag + '-reports', ring, 128, True)
                check(sorted(u64(trbs, i * 16) for i in range(8)) == sorted(values[6:]),
                      'report page mismatch')
        self.record['banks'] = self.banks

    def binding(self, label, device, connected=True, shift=False, caps=False, repeat=False):
        if self.old:
            return
        _, hc, slot, generation = self.origin(device)
        addr, size = self.sym['g_usb_keys']
        check(size == 4 * 64 * 48, 'keyboard state layout')
        data = self.read(label, addr + (64 * hc + slot) * 48, 48)
        expected = (generation if connected else 0, generation, int(shift) * 2, int(caps))
        actual = (u64(data), u64(data, 8), data[22], data[40])
        check(actual == expected and not data[41], f'keyboard state {label} {actual} != {expected}')
        if repeat:
            check(data[16:22] == bytes([HID['v']]) + bytes(5) and
                  data[23:26] == bytes([HID['v'], 2, 1]) and u64(data, 32), 'not repeating at removal')
        else:
            check(not any(data[16:22] + data[23:26] + data[32:40]), 'lingering key ' + label)
        self.record['bindings'][label] = list(actual)

    def persistent(self, round_no):
        if round_no:
            self.type(CONNECTIONS[round_no], 'pci')
            self.completed(f'pci{round_no}')
        count = 1 if self.hub else 2
        text = self.wait(r'^\[USB_DRIVER\] .* users=\d+$', count * (round_no + 1))
        reports = re.findall(r'^\[USB_DRIVER\] (.*)$', text, re.M)
        totals = []
        for hc, line in enumerate(reports[-count:]):
            row = dict(pair.split('=') for pair in line.split())
            # Four controller pages, thirteen per keyboard, and a hub
            # with device, address, EP0 and (now) slot-update contexts.
            expected = (33 if self.old else 34) if self.hub else 17
            if not hc:
                expected += 13 * (round_no if self.old else min(round_no, 1))
            check(row['state'] == 'ready' and row['failure'] == 'none' and row['generation'] == '1'
                  and int(row['owner']) == 131074 + hc and row['dma_known'] == '1' and
                  int(row['persistent']) == int(row['buffers']) == expected and
                  int(row['bytes']) == 4096 * expected and row['quarantined'] == row['uncertain'] == '0',
                  'unexpected persistent DMA ' + line)
            totals.append(expected)
        self.record.setdefault('persistent', []).append(totals)

    def removal(self):
        self.topology('start', (0, 1))
        self.persistent(0)
        for n, device in enumerate(CONNECTIONS[1:], 1):
            prior = CONNECTIONS[n-1]
            self.send(prior, 'shift', True)
            self.tap(prior, 'a', ord('A'), modifiers=2)
            self.tap(1, 'b')
            self.line(f'shift{n}', 'Ab')
            self.binding(f'held{n}', prior, shift=True)
            self.binding(f'neighbor{n}', 1)
            if device == LAST:
                self.send(prior, 'v', True, .70)
                start = self.line('repeating')
                check(re.fullmatch('AbV{2,}', start), 'no active repeat before unplug')
                self.binding('active-repeat', prior, shift=True, repeat=True)
            self.call('device_del', dict(id=f'k{prior}'))
            deferred = self.old and not self.hub
            disable = r'\[XHCI\] Disabling slot ' + ('2' if self.hub else '1') + r'\.\.\. done'
            if deferred:
                # This exact historical image deferred Disable Slot until
                # the next attachment. Keep the old DCBAA and repeat visible.
                self.pause(.60)
            else:
                self.wait(disable, n)
            self.topology(f'detached{n}', (1,))
            self.binding(f'gone{n}', prior, connected=False)
            prefix = 'Ab'
            if device == LAST:
                self.pause(.12)
                prefix = self.line('post-unplug')
                self.pause(.35)
                after = self.line('post-settle')
                check(prefix.startswith(start) and re.fullmatch('AbV{2,}', after) and
                      (len(after) > len(prefix) if deferred else after == prefix), 'repeat retirement')
                for index in range(len(prefix) - 2):
                    self.event(prior, 'v', ord('V'), index > 0, 2)
            self.tap(1, 'c')
            stale = device == LAST and deferred
            alone = self.line(f'alone{n}', None if stale else prefix + 'c')
            if stale:
                check(re.fullmatch('AbV+cV*', alone), 'expected historical delayed repeat')
            self.call('device_add', keyboard(self.role, device))
            self.wait(r'\[HUB-HP\] Device configured at slot 2' if self.hub else r'\[HP\] Enumeration DONE\.', n)
            self.wait(disable, n)
            self.topology(f'replug{n}', (1, device))
            self.binding(f'fresh{n}', device)
            self.binding(f'unchanged{n}', 1)
            self.tap(device, 'd')
            self.tap(1, 'e')
            line = self.line(f'rejoined{n}', None if stale else alone + 'de')
            if stale:
                check(line.startswith(alone) and re.fullmatch('AbV+cV*de', line), 'historical reconnect')
            self.tap(1, 'ret')
            self.completed(f'submit{n}')
            self.persistent(n)
            self.queue(f'cycle{n}', 'default')
        self.type(1, 'clear')
        self.completed('cleared')

    def locks(self):
        self.tap(1, 'caps_lock')
        self.tap(1, 'r', ord('R'))
        if not self.ps2:
            self.binding('caps-on', 1, caps=True)
            self.binding('caps-off', LAST)
            self.tap(LAST, 's', ord('S' if self.old else 's'))
        self.tap(1, 'caps_lock')
        self.tap(1, 't')
        self.line('caps', 'Rt' if self.ps2 else 'RSt' if self.old else 'Rst')
        self.tap(1, 'ret')

    def repeat(self):
        # i8042 typematic is a repeated hardware make. USB receives a single
        # make, two modifier changes and a release, even when many chars arrive.
        device = 1 if self.ps2 else LAST
        self.send(device, 'a', True, .15)
        self.line('one', 'a')
        self.pause(.55)
        if self.ps2:
            self.send(1, 'a', True)
        first = self.line('held-a')
        self.send(device, 'shift', True, .22)
        if self.ps2:
            for _ in range(2):
                self.send(1, 'a', True)
        upper = self.line('held-shift')
        if not self.ps2:
            self.send(1, 'b', True)
            self.send(1, 'b', False, .12)
        self.send(device, 'shift', False, .22)
        if self.ps2:
            self.send(1, 'a', True)
        self.send(device, 'a', False, .15)
        final = self.line('up')
        self.pause(.17)
        self.line('still', final)
        if self.ps2:
            check((first, upper, final) == ('aa', 'aaAA', 'aaAAa'), 'PS/2 make and break')
        else:
            pattern = r'a{4,}ba{3,}' if self.old else r'a{2,}A{2,}bA+a{2,}'
            check(len(first) >= 2 and set(first) == {'a'} and upper.startswith(first) and
                  len(upper) > len(first) and final.startswith(upper) and
                  re.fullmatch(pattern, final), 'USB repeat with modifiers ' + final)
        for n, char in enumerate(final):
            if char == 'b':
                self.event(1, 'b', ord('b'))
            else:
                self.event(device, 'a', ord(char), n > 0, 2 if char == 'A' else 0)
        self.record['repeats'] = dict(first=first, shifted=upper, final=final)
        self.tap(1, 'ret')

    def navigation(self):
        for i in range(1, 10):
            self.type(1, f'a{i}')
        self.type(1, 'abc', submit=False)
        self.line('draft', 'abc')
        check(u32(self.variable('history', 'g_hist_count', 4)) >= 9, 'history depth')
        for device in ([1] if self.ps2 else [1, LAST]):
            if device == LAST:
                self.tap(device, 'right')
                self.line('restore', 'abc')
            for key, position in [('home', 0), ('end', 3), ('left', 2), ('pgup', 2), ('pgdn', 2)]:
                self.tap(device, key)
                page = key == 'pgup' and not self.old
                self.line(f'shell{device}-{key}', 'a2' if page else 'abc',
                          3 if key == 'home' and self.old else position, nav=7 if page else -1)
                if page:
                    check(u32(self.variable(f'saved{device}', 'g_hist_draft_pos', 4)) == 2, 'draft cursor')
        self.tap(1, 'ret')
        self.completed('ready')
        self.queue('history-queue', 'default')
        # Use real empty submissions to leave exactly two visible task rows.
        # End and Page Down must reach different tasks and different pages.
        rows = u32(self.variable('rows', 'g_max_rows', 4))
        y = u32(self.variable('position', 'g_cursor_y', 4))
        fixed = 13 if self.memory_panel else 11 if self.taskman_v2 else 9
        check(0 <= rows - y - fixed <= 160, 'unexpected console geometry')
        for i in range(rows - y - fixed):
            self.tap(1 if self.ps2 or i % 2 else LAST, 'ret', gap=.034)
        check(u32(self.variable('target', 'g_cursor_y', 4)) == rows - fixed, 'TASKMAN origin')
        self.record['padding'] = rows - y - fixed

    def modal(self, name, inputs, selected):
        ui = self.variable(name + '-ui', 'g_ui')
        check(len(ui) in (216, 232), 'modal control layout')
        offset = 32 if len(ui) == 232 else 0
        context = u64(ui, 8 + offset // 2)
        data = self.read(name + '-ctx', context, 248 + offset)
        check(u64(data) == 0x4d4f44414c554931 and
              data[72 + offset:104 + offset].split(b'\0')[0] == b'taskman-ui' and
              data[192 + offset] == 4 and data[197 + offset:199 + offset] == b'\1\0', 'inactive TASKMAN')
        session = u64(data, 120 + offset)
        state = self.read(name, session, 528)
        # The live memory counters precede the original arrays in the model.
        delta = 88 if self.memory_panel else 0
        n, total = struct.unpack_from('<II', state, 124 + delta)
        page, pages, idx, task, lo, hi, moved, changed = struct.unpack_from('<III4xQIIQQ', state, 208 + delta if self.taskman_v2 else 192)
        accepted, ignored, failed = struct.unpack_from('<QQQ', state, 360 + delta if self.taskman_v2 else 328)
        stale = self.old and self.ps2
        want = 0 if stale else n - 1 if selected == 'end' else 2 if selected == 'pgdn' else 0
        check(u32(state) == 50 and u32(state, 16) in (0, 1) and u32(state, 68) == 2 and
              n == total > 4 and task and u64(state, 304 + delta if self.taskman_v2 else 272) and not failed, 'TASKMAN frame geometry')
        check(accepted == inputs and ignored == (inputs if stale else 0) and
              changed == moved == (0 if stale else inputs) and idx == want and
              pages == (n + 1) // 2 and page == idx // 2 and lo == page * 2 and hi == min(n - 1, lo + 1),
              f'TASKMAN {name} selected={idx}/{n} page={page} ignored={ignored} inputs={accepted}')
        for previous in self.record['taskman'].values():
            check(previous['context'] == context and previous['session'] == session and
                  previous['total'] == total and (idx == previous['index']) == (task == previous['task']),
                  'TASKMAN session or identity changed')
        self.record['taskman'][name] = dict(context=context, session=session, total=n, index=idx, task=task,
                                           page=page, pages=pages, inputs=inputs, ignored=ignored)

    def taskman(self):
        self.type(1, 'taskman 50')
        text = self.wait(re.escape(TASKMAN))
        ui = re.findall(r'\[TASKMAN\]\[OWNER\] shell_id=\d+ ui_id=(\d+) distinct=1', text)
        check(len(ui) == 1, 'missing UI owner')
        self.pause(.25)
        self.route = 2
        self.modal('open', 0, 'home')
        n = 0
        for device in ([1] if self.ps2 else [1, LAST]):
            for key in ('end', 'home', 'pgdn', 'pgup'):
                self.tap(device, key, gap=.10)
                n += 1
                self.modal(f'modal{device}-{key}', n, key)
        self.tap(1 if self.ps2 else LAST, 'esc')
        if self.old and self.ps2:
            self.pause(.40)
            self.modal('no-escape', n, 'home')
            self.line('blocked', 'taskman 50', active=False)
        else:
            self.wait(r'\[MODAL\] session_end OK')
            self.wait(r'\[REAPER\] FREE id=' + ui[0] + r' generation=\d+ reason=NORMAL stack_bytes=16384')
            if not self.production:
                self.wait(r'\[STACK_GUARD\]\[RETIRE\] .* task=' + ui[0] + r' .* status=COMPLETE crc=[0-9a-f]+$')
            self.line('resumed', '')
            self.route = 3
            self.census(2)

    def queue(self, label, name):
        if self.old:
            return
        default = name == 'default'
        capacity = 512 if name == 'keyboard' else 128
        destination = {'keyboard': 3, 'default': 1, 'modal': 2}[name]
        wanted = [(1 if destination == 3 else r, event) for r, event in self.expected
                  if destination == 3 or (r != 2) == default]
        storage = 'g_' + name + '_storage'
        data = self.variable(label, storage, capacity * 40)
        state = self.variable(label + '-queue', 'g_' + name + '_queue')
        n = len(wanted)
        check(u64(state) == self.sym[storage][0] and
              struct.unpack_from('<IIIIQ', state, 8) == (capacity, n % capacity, n % capacity, 0, n + 1)
              and u64(state, 40) == u64(state, 48) == n and
              not any(u64(state, i) for i in (64, 72, 112, 120, 128)), 'queue mismatch ' + label)
        # Old entries remain in storage after an ordinary pop. Observe the
        # default queue at multiple cuts so a wrap cannot hide early events.
        last = self.record.setdefault('events', {}).get(name, 0)
        check(last <= n <= last + capacity, 'unobserved queue wrap ' + label)
        for i in range(max(0, n - capacity), n):
            generation, event = wanted[i]
            offset = 40 * (i % capacity)
            actual = data[offset:offset + 33]
            expect = event + struct.pack('<QQB', i + 1, generation, destination)
            check(actual == expect, f'{label} event {i + 1}: {actual.hex()} != {expect.hex()}')
        self.record['events'][name] = n

    def diagnostics(self):
        if not self.production:
            self.type(1, 'taskdiag input')
            text = self.wait(r'^\[TASKDIAG\]\[INPUT-LOSS\] .*modal_stale_pop=\d+$')
            self.completed('diagnostic')
        raw = self.variable('stats', 'g_keyboard_stats', 104)
        actual = dict(zip(STATS, struct.unpack('<13Q', raw), strict=True))
        expected = dict.fromkeys(STATS, 0)
        n = len(self.expected)
        repeats = sum(data[7] for _, data in self.expected)
        if self.ps2:
            expected.update(ps2_bytes=self.ps2_bytes, ps2_events=n, ps2_repeats=repeats)
        else:
            expected.update(usb_attaches=6, usb_detaches=4, usb_events=n,
                            usb_reports=sum(map(len, self.hid.values())), usb_repeats=repeats)
        check(actual == expected, f'input counters {actual} != {expected}')
        for queue in ('default', 'modal', 'keyboard'):
            self.queue('final-' + queue, queue)
        self.record['stats'] = actual
        if self.production:
            return

        def fields(tag):
            lines = [s for s in text.splitlines() if s.startswith('[TASKDIAG][' + tag + '] ')]
            check(len(lines) == 1, 'missing TASKDIAG ' + tag)
            parts = lines[0].split()[1:]
            if tag == 'INPUT':
                check(parts.pop(0) == 'PASS' and parts.pop(0) == 'route=DEFAULT', 'route')
            pairs = [s.split('=') for s in parts]
            result = {k: int(v) for k, v in pairs}
            check(len(result) == len(pairs), 'duplicate counter')
            return result
        reported = fields('KEYBOARD')
        reported['usb_attaches'] = reported.pop('usb_attach')
        reported['usb_detaches'] = reported.pop('usb_detach')
        # Enter has invoked the command. Its release may still be on the wire.
        counter = 'ps2_bytes' if self.ps2 else 'usb_reports'
        check(reported == actual or reported == dict(actual, **{counter: actual[counter] - 1}),
              'unexpected diagnostic input count')
        loss = fields('INPUT-LOSS')
        check(set(loss) == set(('fifo_depth fifo_peak fifo_full fifo_stale_push fifo_stale_pop route_stale '
                                'default_stale_push default_stale_pop modal_stale_push modal_stale_pop').split())
              and 0 < loss['fifo_peak'] <= 512 and not any(v for k, v in loss.items() if k != 'fifo_peak'),
              'unexpected input loss')
        m = self.record['events']['modal']
        check(fields('INPUT') == dict(generation=3, dispatch_sequence=n, default_depth=0,
              modal_depth=0, default_push=n-m, default_pop=n-m, default_drain=1, modal_push=m,
              modal_pop=m, modal_drain=2, default_drop=0, modal_drop=0, default_routed=n-m,
              modal_routed=m, typed_ahead_drops=0, modal_tail_drops=0, transition_failures=0),
              'router census')
        self.record['loss'] = loss

    def run(self, ident):
        self.call('qmp_capabilities')
        check(self.call('query-uuid')['UUID'] == ident, 'QMP identity')
        self.call('cont')
        text = self.wait(POWER['READY'])
        check(len(re.findall(POWER['IMAGE'], text, re.M)) == int(self.production), 'boot image profile')
        for marker in ('[UEFI] kernel.elf loaded.', '[KERNEL] ENTRY OK',
                       '[PHYSICAL][HANDOFF] READY version=2 reservations=checked',
                       '[IRQ][BOOTSTRAP] SERVICES_ACTIVE', '[BOOT][SHELL_READY] PASS',
                       '[BOOT][RUNTIME_READY] PASS cpus=4/4 scheduler=1 dpc=1 shell=1 input=1',
                       '[BOOT][TEST_READY] PASS autorun=0 selftests=0'):
            check(text.count(marker) == 1, 'boot marker ' + marker)
        check(text.count('[XHCI] Keyboard ready') == (0 if self.ps2 else 2) and
              text.count('[SUCCESS] XHCI Init Done.') == (2 if self.role == 'dual' else int(self.hub)),
              'wrong USB devices at boot')
        for owner in ('DEVICE', 'USB_SERVICE'):
            tid = re.findall(r'\[BOOT\]\[' + owner + r'_OWNER\] id=(\d+) generation=\d+', text)
            check(len(tid) == 1, 'missing boot owner')
            self.wait(r'\[REAPER\] FREE id=' + tid[0] + r' generation=\d+ reason=NORMAL stack_bytes=16384')
            if not self.production:
                self.wait(r'\[STACK_GUARD\]\[RETIRE\] .* task=' + tid[0] + r' .* status=COMPLETE crc=[0-9a-f]+$')
        self.census(1)
        if not self.ps2:
            self.removal()
        self.locks()
        self.repeat()
        self.queue('after-repeat', 'default')
        self.navigation()
        self.queue('before-modal', 'default')
        self.taskman()
        if not self.old:
            self.diagnostics()
        if not self.ps2:
            self.topology('final', (1, LAST))
            self.binding('final1', 1)
            self.binding('final2', LAST)
        check(self.call('query-status')['status'] == 'running', 'guest stopped')
        self.call('quit')
        return self.record

    def closed(self):
        self.q.complete(self.ps2)
        data = POWER['decode'](self.text)
        n = 1 if self.old and self.ps2 else 2
        check(not re.search(FATAL, data) and data.count('[KERNEL] ENTRY OK') == 1 and
              data.count('[MEM][SUMMARY]') == len(re.findall(POWER['MEM'], data, re.M)) == n and
              data.count('[CPU][SUMMARY]') == len(re.findall(
                  r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ', data, re.M)) == n and
              re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', data, re.M) == list('0123') * n,
              'boot or inventory')
        check(data.count('[MODAL] session_begin OK') == data.count(TASKMAN) == 1 and
              data.count('[MODAL] session_end OK') == n - 1 and
              re.search(r'\[TASKMAN\]\[OWNER\] shell_id=\d+ ui_id=\d+ distinct=1', data),
              'modal ownership')
        if self.ps2:
            check('[XHCI]' not in data and not list(self.folder.glob('*.pcap')), 'USB on PS/2 guest')
            return
        self.record['reports'] = {}
        for i, want in self.hid.items():
            name = f'k{i}.pcap'
            seen = packets(self.changes[name] if name in self.changes else (self.folder / name).read_bytes())
            check(len(seen) == len(want), f'{name} has {len(seen)} reports instead of {len(want)}')
            for n, (report, expected) in enumerate(zip(seen, want, strict=True)):
                trb = self.rings[i] + (n % 255) * 16
                check(report == (trb, self.origin(i)[2], expected), f'{name} TRB or HID mismatch {n}')
            self.record['reports'][name] = len(seen)


def launch(folder, role, old, image, firmware):
    folder.mkdir()
    (folder / 'samples').mkdir()
    inputs = BOOT['prepare'](folder, image, role, None)
    check((inputs == OLD) == old, 'expected the exact previous lab image only in baseline mode')
    data = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    (folder / 'symbols.txt').write_bytes(data)
    check(('g_keyboard_stats' in symbols(data)) != old, 'wrong ELF profile')
    code, variables = [firmware / x for x in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd')]
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder / 'vars.fd')
    ident = str(uuid.uuid4())
    argv = command(role, ident, code)
    save(folder / 'launch.json', dict(command=argv, uuid=ident, inputs=inputs, code=str(code)))
    start = time.monotonic_ns()
    with (folder / 'qemu.log').open('wb') as err, (folder / 'qmp.jsonl').open('w') as trace, \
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
                trial = Trial(folder, role, old, q, proc)
                save(folder / 'observed.json', trial.run(ident))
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


def read_json(path):
    return json.loads(path.read_text())


def verify(folder, role, old):
    process = read_json(folder / 'process.json')
    check(not process['forced'] and process['exit'] == 0 and not (folder / 'qemu.log').read_bytes(),
          'unclean exit')
    info = read_json(folder / 'launch.json')
    check(info['command'] == command(role, info['uuid'], info['code']) and
          all(sha(folder / k) == info['inputs'][k] for k in OLD if k != 'disk.img') and
          all((info['inputs'][k] == v) for k, v in OLD.items()) == old, 'launch mismatch')
    check(subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10) ==
          (folder / 'symbols.txt').read_bytes(), 'ELF symbols changed')
    rows = [json.loads(line) for line in (folder / 'qmp.jsonl').read_text().splitlines()]
    length = (folder / 'console.log').stat().st_size
    replay = Replay(rows, length)
    trial = Trial(folder, role, old, replay)
    observed = trial.run(info['uuid'])
    check(read_json(folder / 'observed.json') == observed, 'closed samples differ')
    trial.closed()
    refused = controls(folder, role, old, rows, info['uuid'], length)
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*')) if p.is_file()}
    return dict(role=role, inputs=info['inputs'], observed=observed, refused=refused, hashes=hashes)


def controls(folder, role, old, rows, ident, length):
    """Replay one changed observation at a time without using any saved verdict as the oracle."""
    rejected = {}

    def refuse(label, changes=None, trace=None):
        try:
            t = Trial(folder, role, old, Replay(trace or rows, length), changes=changes)
            t.run(ident)
            t.closed()
        except (RuntimeError, ValueError, struct.error) as exc:
            rejected[label] = str(exc)
            return
        raise RuntimeError('accepted negative control ' + label)

    def flip(label, sample, pos):
        key = 'samples/' + sample + '.bin'
        changed = bytearray((folder / key).read_bytes())
        changed[pos] ^= 1
        refuse(label, {key: bytes(changed)})

    def wire(label, predicate, edit):
        records = rows.copy()
        for i, row in enumerate(records):
            msg = json.loads(row['wire'])
            if predicate(msg):
                edit(msg)
                records[i] = dict(row, wire=json.dumps(msg))
                refuse(label, trace=records)
                return
        raise RuntimeError('missing QMP anchor')

    wire('wrong input destination', lambda m: m.get('execute') == 'input-send-event',
         lambda m: m['arguments'].update(device='video0'))
    wire('premature shutdown', lambda m: m.get('event') == 'SHUTDOWN',
         lambda m: m['data'].update(guest=True))
    flip('bad CapsLock', 'caps', 0)
    flip('changed after release', 'still', 0)
    flip('Home cursor', 'shell1-home', 260)
    flip('End cursor', 'shell1-end', 260)
    flip('Page Up text', 'shell1-pgup', 0)
    flip('Page Down cursor', 'shell1-pgdn', 260)
    flip('wrong modal owner', 'open-ctx', 0)
    v2 = b' T scheduler_snapshot_buffered' in (folder / 'symbols.txt').read_bytes()
    delta = 88 if b' T taskman_memory_lines' in (folder / 'symbols.txt').read_bytes() else 0
    flip('wrong selection', 'modal1-end', 216 + delta if v2 else 200)
    flip('wrong page', 'modal1-pgdn', 208 + delta if v2 else 192)
    flip('ignored Page Up', 'modal1-pgup', 368 + delta if v2 else 336)
    if not old:
        flip('event source', 'final-keyboard', 2)
        flip('stale generation', 'final-keyboard', 8)
        flip('route generation', 'final-modal', 24)
        flip('FIFO loss', 'final-keyboard-queue', 72)
        flip('default loss', 'final-default-queue', 72)
        flip('modal loss', 'final-modal-queue', 72)
        flip('repeat count', 'stats', 88 if role == 'ps2' else 48)
    if role != 'ps2':
        wire('wrong removal', lambda m: m.get('execute') == 'device_del',
             lambda m: m['arguments'].update(id='k1'))
        flip('cross-keyboard Shift', 'shift1', 1)
        flip('inherited Shift', 'rejoined1', 3)
        flip('missing repetition', 'repeating', 2)
        flip('wrong context', 'start-hc0-dcbaa', 16 if role == 'hub' else 8)
        refuse('misrouted PCAP', {'k0.pcap': (folder / 'k1.pcap').read_bytes()})
        refuse('truncated USB capture', {'k1.pcap': (folder / 'k1.pcap').read_bytes()[:-1]})
        log = (folder / 'console.log').read_bytes()
        n = (b'46' if old else b'47') if role == 'hub' else b'30'
        refuse('persistent page mismatch', {'console.log': log.replace(b'persistent=' + n, b'persistent=99', 1)})
        if not old:
            flip('lost pending Shift', 'held2', 22)
            flip('wrong unplug generation', 'gone3', 0)
            flip('reused generation', 'fresh4', 0)
            flip('repeat after detach', 'post-settle', 2)
            flip('wrong bank', 'replug2-k4-pages', 228)
            flip('replaced page', 'replug4-k8-pages', 1)
            flip('wrong report TRB', 'replug3-k6-reports', 0)
    return rejected


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--replay', type=Path, help='verify a closed directory without starting QEMU')
    parser.add_argument('--baseline', action='store_true', help='only the pinned prior lab image')
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--role', choices=ROLES, help='one diagnostic guest only')
    args = parser.parse_args()
    os.umask(0o077)
    scripts = [Path(__file__), HERE / 'test-platform-power.py', HERE / 'test-platform-boot.py',
               HERE / 'boot_protocol.py']
    hashes = {s.name: sha(s) for s in scripts}
    if args.replay:
        if args.image or args.output or args.role or args.baseline:
            parser.error('use --replay DIRECTORY on its own')
        root = args.replay.resolve(strict=True)
        saved = read_json(root / 'receipt.json')
        old = saved['image'] == OLD['disk.img']
        roles = [row['role'] for row in saved['roles']]
        status = 'BASELINE_KEYBOARD_PATHS' if old else 'PASS_KEYBOARD_PATHS'
        if len(roles) == 1 and roles[0] in ROLES:
            status += '_SINGLE'
        else:
            check(roles == list(ROLES), 'role set')
        check(saved['scripts'] == hashes and saved['status'] == status and
              not (root / 'refusal.json').exists(), 'replay identity')
        for role, row in zip(roles, saved['roles'], strict=True):
            check(verify(root / role, role, old) == row == read_json(root / (role + '.json')) and
                  saved['image'] == row['inputs']['disk.img'], 'changed evidence ' + role)
        print('REPLAY', status, sha(root / 'receipt.json'))
        return 0
    if not args.image or not args.output:
        parser.error('provide --image and a new --output')
    root = args.output.resolve()
    root.mkdir(parents=True)
    digest = sha(args.image)
    results = []
    for role in ([args.role] if args.role else ROLES):
        try:
            folder = root / role
            launch(folder, role, args.baseline, args.image, args.firmware.resolve(strict=True))
            result = verify(folder, role, args.baseline)
            check(result['inputs']['disk.img'] == digest == sha(args.image) and
                  all(sha(s) == hashes[s.name] for s in scripts), 'input changed')
            results.append(result)
            save(root / (role + '.json'), result)
            print(role, 'replayed', flush=True)
        except Exception as exc:
            save(root / 'refusal.json', dict(role=role, status='REFUSED', error=str(exc)))
            print(role, 'REFUSED', exc, file=sys.stderr)
            return 1
    status = 'BASELINE_KEYBOARD_PATHS' if args.baseline else 'PASS_KEYBOARD_PATHS'
    if args.role:
        status += '_SINGLE'
    save(root / 'receipt.json', dict(status=status, scripts=hashes, image=digest, roles=results))
    print(status, sha(root / 'receipt.json'))
    return 0


if __name__ == '__main__':
    sys.exit(main())
