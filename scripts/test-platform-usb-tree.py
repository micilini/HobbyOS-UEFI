#!/usr/bin/env python3
"""Exercise the last USB2 roots, five hubs and optional USB2/USB3 lab devices."""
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
import time
import uuid

HERE = Path(__file__).resolve().parent
KEYS = runpy.run_path(str(HERE / 'test-keyboard-paths.py'))
POWER = KEYS['POWER']
check, save, sha = KEYS['check'], KEYS['save'], KEYS['sha']
u32, u64, NS = KEYS['u32'], KEYS['u64'], KEYS['NS']
# QEMU qemu-xhci pairs each USB2 port with a USB3 port. Request the full
# field width and check the actual limits via QOM, HCSPARAMS1 and PORTSC.
PAIRS, PORTS, DEPTH = 15, 8, 5
ROOT = PAIRS * 2
PATHS = [str(PAIRS) + f'.{PORTS}' * i for i in range(DEPTH + 1)]


def keyboard(index):
    hc = index % 2
    return dict(driver='usb-kbd', id=f'k{index}', display=f'video{hc}', pcap=f'k{index}.pcap',
                bus=f'hc{hc}.0', port=PATHS[0 if hc else DEPTH])


def storage(hc):
    return dict(driver='usb-storage', id=f'd{hc}', drive=f'media{hc}', bus=f'hc{hc}.0',
                port=PATHS[-2] + '.7' if hc == 0 else '14', pcap=f'd{hc}.pcap')


def command(ident, code, lab):
    args = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=off', '-cpu', 'host',
            '-smp', '4', '-m', '1024M', '-S', '-uuid', ident, '-net', 'none',
            '-vga', 'none', '-display', 'none', '-monitor', 'none', '-qmp', 'unix:qmp,server=on,wait=off',
            '-serial', 'file:console.log', '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd', '-drive', 'format=raw,file=disk.img,snapshot=on',
            '-device', 'VGA,id=video0,addr=1', '-device', 'secondary-vga,id=video1,addr=4']
    for hc in range(2):
        args += ['-device', f'qemu-xhci,id=hc{hc},addr={hc + 2},p2=255,p3=255']
        if lab:
            # Zero-filled virtual media only. No host device or backing file.
            args += ['-blockdev', f'driver=null-co,node-name=media{hc},size=1048576,read-zeroes=on']
    for i in range(DEPTH):
        capture = f',pcap=hub{i}.pcap' if lab else ''
        args += ['-device', f'usb-hub,id=hub{i},ports={PORTS},bus=hc0.0,port={PATHS[i]}{capture}']
    for i in range(2):
        fields = keyboard(i)
        args += ['-device', fields.pop('driver') + ''.join(f',{k}={v}' for k, v in fields.items())]
    return args


def route(depth):
    return sum(PORTS << (4 * i) for i in range(depth))


def descriptors(raw):
    """Independently read the USB device descriptor from each control endpoint."""
    check(raw[:8] == bytes.fromhex('d4c3b2a102000400') and u32(raw, 20) == 220, 'USB trace format')
    offset, ids = 24, set()
    while offset < len(raw):
        _, _, size, full = struct.unpack_from('<IIII', raw, offset)
        offset += 16
        check(size == full and size >= 64 and offset + size <= len(raw), 'short descriptor trace')
        packet = raw[offset:offset + size]
        offset += size
        if packet[8:11] == b'C\x02\x80' and packet[64:66] == b'\x12\x01' and size == 82:
            check(struct.unpack_from('<iII', packet, 28) == (0, 18, 82), 'control completion')
            ids.add((packet[11], *struct.unpack_from('<HH', packet, 72)))
    return ids


def monitor_rows(rows):
    """QEMU reports each storage backend's SCSI child by path only."""
    for row in rows:
        msg = json.loads(row['wire'])
        if msg.get('event') == 'DEVICE_DELETED' and 'device' not in msg['data']:
            path = msg['data']['path']
            check(row['direction'] == 'rx' and re.fullmatch(r'/machine/peripheral/(d[01])/\1\.0/legacy\[0\]', path),
                  'unexpected SCSI child')
            msg['data']['device'] = path
            row = dict(row, wire=json.dumps(msg))
        yield row


class Tree(KEYS['Trial']):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.down = {i: set() for i in range(4 if self.production else 5)}
        self.hid = {i: [] for i in self.down}
        self.lab = self.role == 'lab'
        self.storage = False
        self.inventories = []
        check(self.production != self.lab, 'wrong build profile')

    def origin(self, device):
        hc = device % 2
        return 2, hc, 1 if hc else DEPTH + 1, 1 + device // 2

    def hub_table(self, label, leaf):
        table = self.variable(label + '-hubs', 'usb_hub_list', 4 * 63 * 80)
        for i in range(4 * 63):
            row = table[i * 80:(i + 1) * 80]
            if i >= DEPTH:
                check(not row[4], 'unexpected extra hub')
                continue
            check(u32(row) == 0 and row[4:9] == bytes([1, i + 1, i, PORTS, ROOT]) and
                  u32(row, 12) == route(i) and row[16:18] == bytes([i - 1 if i else 255, PORTS if i else 0]) and
                  (u64(row, 24), u64(row, 32)) == (1, 1) and row[40:47] == bytes([1, 0, 0, 0, 0, 0, 1]),
                  f'hub ownership {label} {i}')
            child = bytearray(32)
            if i + 1 < DEPTH or leaf:
                child[PORTS] = i + 2
            if self.storage and i + 1 == DEPTH:
                child[7] = 7
            check(row[47:79] == child, f'hub children {label} {i}')

    def hub_input(self, slot, address, stride):
        # QEMU keeps the route and state but need not mirror Hub and NumPorts
        # in its output slot. Verify those fields in the issued input page.
        start, size = self.sym['slot_pages']
        check(size == 4 * 64 * 256, 'hub DMA layout')
        pages = self.read(f'hub{slot}-pages', start + slot * 256, 256)
        check(u32(pages, 224) == 0x27 and not any(pages[228:235]) and
              not any(pages[240:256]), 'hub issued pages or retained control')
        bank = [p - 0xffff800000000000 if p else 0 for p in struct.unpack_from('<14Q', pages)]
        check(bank[0] == address and len(set(bank)) == 5 and
              all(4096 <= bank[i] < 1024 ** 3 and bank[i] % 4096 == 0 for i in (0, 1, 2, 5)),
              'hub DMA pages')
        check(not any((set(bank) & set(old)) - {0} for old in self.banks.values()), 'hub DMA alias')
        self.banks[f'hub{slot}'] = bank
        data = self.read(f'hub{slot}-input', bank[5], 2 * stride, True)
        expected = bytearray(2 * stride)
        struct.pack_into('<I', expected, 4, 1)
        struct.pack_into('<II', expected, stride, (1 << 27) | (1 << 26) | (1 << 20) | route(slot - 1),
                         (PORTS << 24) | (ROOT << 16))
        check(data == expected, 'hub input context')

    def topology(self, label, ids):
        self.hub_table(label, any(i % 2 == 0 for i in ids))
        info = self.call('human-monitor-command', {'command-line': 'info usb'})
        devices = re.findall(r'Device (\d+)\.(\d+), Port ([\d.]+), Speed (\d+) Mb/s, '
                             r'Product QEMU USB (Hub|Keyboard|MSD), ID: (\w+)', info)
        want = [('0', str(i + 1), PATHS[i], '12', 'Hub', f'hub{i}') for i in range(DEPTH)]
        for i in ids:
            _, hc, slot, _ = self.origin(i)
            want.append((str(hc), str(slot), keyboard(i)['port'], '480' if hc else '12',
                         'Keyboard', f'k{i}'))
        if self.storage:
            want.extend([('0', '7', storage(0)['port'], '12', 'MSD', 'd0'),
                         ('1', '2', storage(1)['port'], '5000', 'MSD', 'd1')])
        check(sorted(devices) == sorted(want) and info.count('Device ') == len(want), 'USB paths ' + info)
        slots = {}
        for hc in range(2):
            def read(name, addr, size):
                return self.read(f'{label}-hc{hc}-{name}', addr, size, True)

            pci = read('pci', 0xe0010000 + hc * 0x8000, 64)
            check(u32(pci) == 0x000d1b36 and pci[4] & 6 == 6, 'unexpected PCI function')
            base = u64(pci, 16) & ~15
            check(base == 0x7000000000 + (0 if hc else 0x4000), 'BAR')
            regs = read('regs', base, 128)
            check(regs[0] == 64 and regs[7] == ROOT and u32(regs, 64) & 7 == 5 and not u32(regs, 68) & 1,
                  'xHCI active and root count')
            ports = read('ports', base + 64 + 0x400, ROOT * 16)
            present = [i + 1 for i in range(ROOT) if u32(ports, i * 16) & 1]
            key = next((i for i in ids if i % 2 == hc), None)
            roots = [] if hc and key is None else [ROOT]
            if hc and self.storage:
                roots.insert(0, 14)
                check(u32(ports, 13 * 16) & 0x3c03 == 0x1003, 'SuperSpeed port 14')
            check(present == roots, 'connected roots')
            if ROOT in present:
                status = u32(ports, (ROOT - 1) * 16)
                check(status & 3 == 3 and (status >> 10) & 15 == (3 if hc else 1), 'last root not enabled')
            stride = 64 if regs[16] & 4 else 32
            dcbaa = read('dcbaa', u64(regs, 112), 64 * 8)
            for slot in range(1, 64):
                address = u64(dcbaa, slot * 8)
                hub = hc == 0 and slot <= DEPTH
                attached = key is not None and self.origin(key)[2] == slot
                disk = self.storage and slot == (2 if hc else 7)
                check(bool(address) == (hub or attached or disk), f'{label} hc{hc} unexpected slot {slot}')
                if not address:
                    continue
                context = read(f'slot{slot}', address, stride * 4)
                if disk:
                    root, path, speed = (14, 0, 4) if hc else (ROOT, 0x78888, 1)
                    check(context[6] == root and u32(context) & 0xffffff == (speed << 20) | path and
                          context[15] >> 3 == 2, 'storage not addressed or wrong route')
                    slots[f'{hc}:{slot}'] = dict(root=root, route=path, context=address, driver='unsupported')
                    continue
                path = route(slot - 1)
                check(context[6] == ROOT and u32(context) & 0xfffff == path, 'physical root or route')
                slots[f'{hc}:{slot}'] = dict(root=ROOT, route=path, context=address)
                if hub:
                    check(context[15] >> 3 == 3, 'hub not configured')
                    if label == 'boot':
                        self.hub_input(slot, address, stride)
                    continue
                ep = context[stride * 3:]
                ring = u64(ep, 8) & ~4095
                check(context[15] >> 3 == 3 and ep[0] & 7 == 1 and (ep[4] >> 3) & 7 == 7,
                      'slot not configured on interrupt IN')
                check(4096 <= ring < 1024 ** 3, 'DMA address')
                link = read('link', ring + 255 * 16, 16)
                check(u64(link) == ring and u32(link, 12) >> 10 & 63 == 6, 'TRB link')
                check(self.rings.setdefault(key, ring) == ring, 'live keyboard moved')
                self.binding(f'{label}-k{key}', key)
                if label == 'boot' or (label in ('hub-back', 'rejoined') and hc == 0) or (label == 'root-back' and hc == 1):
                    self.pages(label, key, address, u64(context, stride + 8) & ~4095, ring, stride)
                slots[f'{hc}:{slot}'].update(key=key, ring=ring)
        check(len({self.rings[i] for i in ids}) == len(ids), 'shared keyboard ring')
        self.record['ports'][label] = slots

    def run(self, ident):
        self.call('qmp_capabilities')
        check(self.call('query-uuid')['UUID'] == ident, 'QMP identity')
        for hc in range(2):
            for name in ('p2', 'p3'):
                check(self.call('qom-get', dict(path=f'/machine/peripheral/hc{hc}', property=name)) == PAIRS,
                      'effective capacity ' + name)
        self.call('cont')
        text = self.wait(POWER['READY'])
        check(len(re.findall(POWER['IMAGE'], text, re.M)) == int(self.production), 'boot profile')
        for marker in ('[UEFI] kernel.elf loaded.', '[KERNEL] ENTRY OK',
                       '[PHYSICAL][HANDOFF] READY version=2 reservations=checked',
                       '[IRQ][BOOTSTRAP] SERVICES_ACTIVE', '[BOOT][SHELL_READY] PASS',
                       '[BOOT][RUNTIME_READY] PASS cpus=4/4 scheduler=1 dpc=1 shell=1 input=1',
                       '[BOOT][TEST_READY] PASS autorun=0 selftests=0'):
            check(text.count(marker) == 1, 'boot marker ' + marker)
        for marker in ('[XHCI] Keyboard ready', '[SUCCESS] XHCI Init Done.',
                       '[XHCI] Ports detected: USB2=15 USB3=15', '[PORT 30] CONNECTED. [USB2]'):
            check(text.count(marker) == 2, 'controller marker ' + marker)
        check(re.findall(r'^\[USB_ROOT_PORTS\] .*$', text, re.M) ==
              [f'[USB_ROOT_PORTS] hc={hc} reported=30 usb2=15 usb3=15 excluded=0 conflicts=0 invalid=0'
               for hc in range(2)], 'root census')
        hubs = re.findall(r'\[USB_HUB\] Slot: (\d+) Root Port: (\d+) Route: 0x([0-9a-fA-F]+) Depth: (\d+)', text)
        check([(int(s), int(p), int(r, 16), int(d)) for s, p, r, d in hubs] ==
              [(d + 1, ROOT, route(d), d) for d in range(DEPTH)] and
              text.count('[USB_HUB] Hub has 8 ports') == DEPTH, 'hub depth and route')
        self.topology('boot', (0, 1))
        # Complete one command across each replacement, using the other
        # keyboard while the removed endpoint has no live slot.
        self.tap(0, 'm')
        self.line('first', 'm')
        self.call('device_del', dict(id='k0'))
        self.wait(r'\[XHCI\] Disabling slot 6\.\.\. done')
        self.topology('hub-gone', (1,))
        self.binding('removed0', 0, connected=False)
        self.tap(1, 'e')
        self.line('second', 'me')
        self.call('device_add', keyboard(2))
        self.wait(r'\[HUB-HP\] Device configured at slot 6')
        self.topology('hub-back', (2, 1))
        self.tap(2, 'm')
        self.line('third', 'mem')
        self.tap(2, 'ret')
        self.wait(POWER['MEM'])
        self.completed('mem')
        self.tap(1, 'c')
        self.line('fourth', 'c')
        self.call('device_del', dict(id='k1'))
        self.wait(r'\[XHCI\] Disabling slot 1\.\.\. done')
        self.topology('root-gone', (2,))
        self.binding('removed1', 1, connected=False)
        self.tap(2, 'p')
        self.line('fifth', 'cp')
        self.call('device_add', keyboard(3))
        self.wait(r'\[HP\] Enumeration DONE\.')
        self.topology('root-back', (2, 3))
        self.tap(3, 'u')
        self.line('sixth', 'cpu')
        self.tap(3, 'ret')
        self.wait(KEYS['CPU'])
        self.completed('cpu')
        self.type(2, 'pci')
        self.wait(r'^\[USB_INSTANCE\] hc=1 owner=131075 vector=65 port=30 slot=1 dci=3 reports=4$')
        self.completed('pci')
        if self.lab:
            self.exercise_lab()
        self.queue('keyboard', 'keyboard')
        self.queue('default', 'default')
        self.queue('modal', 'modal')
        raw = self.variable('stats', 'g_keyboard_stats', 104)
        actual = dict(zip(KEYS['STATS'], struct.unpack('<13Q', raw), strict=True))
        expected = dict.fromkeys(KEYS['STATS'], 0)
        if self.lab:
            expected.update(usb_attaches=5, usb_detaches=3, usb_reports=88, usb_events=44)
        else:
            expected.update(usb_attaches=4, usb_detaches=2, usb_reports=24, usb_events=12)
        check(actual == expected, f'keyboard statistics {actual}')
        self.record['stats'] = actual
        check(self.call('query-status')['status'] == 'running', 'guest stopped')
        self.call('quit')
        return self.record

    def diagnosis(self, label, ids, sender):
        self.topology(label, ids)
        self.type(sender, 'usbdiag', submit=False)
        self.line(label + '-cmd', 'usbdiag')
        # Keep Enter pressed through the snapshot so the release cannot race
        # the report counter captured by the command itself.
        self.send(sender, 'ret', True, .01)
        self.event(sender, 'ret', 10)
        text = self.wait(r'^\[USB_DRIVER\] owner=131075 .* users=\d+$', 3 + len(self.inventories))
        self.inventories.append(dict(label=label, ids=list(ids), storage=self.storage,
                                     reports={str(i): len(self.hid[i]) for i in ids},
                                     rows=self.inventory_rows(ids)))
        check(re.findall(r'^\[USB_DEVICE\].*$', text, re.M) ==
              [line for sample in self.inventories for line in sample['rows']], 'usbdiag inventory ' + label)
        self.send(sender, 'ret', False)
        self.completed(label + '-done')

    def inventory_rows(self, ids):
        rows = []

        def add(hc, root, generation, parent, port, slot, life, ident, speed, driver, reports=0):
            rows.append(f'[USB_DEVICE] hc={hc} root={root} generation={generation} parent={parent} '
                        f'port={port} slot={slot} life={life} {ident} speed={speed} tt_slot=0 tt_port=0 '
                        f'driver={driver} reports={reports} protocol={3 if root == 14 else 2} '
                        f'device_class={9 if driver == "hub" else 0} control_blocked=0')

        for depth in range(DEPTH):
            add(0, ROOT, 1, depth, PORTS if depth else 0, depth + 1, 1, 'vid=0409 pid=55aa', 1, 'hub')
        if self.storage:
            add(0, ROOT, 1, 5, 7, 7, 1, 'vid=46f4 pid=0001', 1, 'unsupported')
        for device in ids:
            if device != 3:
                add(0, ROOT, 1, 5, PORTS, 6, device + 1, 'vid=0627 pid=0001', 1, 'keyboard',
                    len(self.hid[device]))
        if self.storage:
            add(1, 14, 1, 0, 0, 2, 1, 'vid=46f4 pid=0001', 4, 'unsupported')
        add(1, ROOT, 3, 0, 0, 1, 3, 'vid=0627 pid=0001', 3, 'keyboard', len(self.hid[3]))
        return rows

    def exercise_lab(self):
        self.call('device_add', storage(0))
        self.wait(r'\[HUB-HP\] Device configured at slot 7')
        self.call('device_add', storage(1))
        self.wait(r'\[HP\] Enumeration DONE\.', 2)
        self.storage = True
        self.diagnosis('expanded', (2, 3), 2)
        self.call('device_del', dict(id='k2'))
        self.wait(r'\[XHCI\] Disabling slot 6\.\.\. done', 2)
        self.binding('removed2', 2, connected=False)
        self.diagnosis('unplugged', (3,), 3)
        self.call('device_add', keyboard(4))
        self.wait(r'\[HUB-HP\] Device configured at slot 6', 2)
        self.diagnosis('rejoined', (4, 3), 4)
        self.call('device_del', dict(id='d0'))
        self.wait(r'\[XHCI\] Disabling slot 7\.\.\. done')
        self.call('device_del', dict(id='d1'))
        self.wait(r'\[XHCI\] Disabling slot 2\.\.\. done')
        self.storage = False
        self.diagnosis('clean', (4, 3), 3)
        self.record['inventories'] = self.inventories

    def closed(self):
        events = ['RESUME', 'k0', 'k1']
        if self.lab:
            events.append('k2')
            for device in ('d0', 'd1'):
                events.extend([f'/machine/peripheral/{device}/{device}.0/legacy[0]', device])
        check(self.q.seq == len(self.q.calls) and self.q.events == events + ['SHUTDOWN'],
              'wrong QMP events or unfinished exercise')
        text = POWER['decode'](self.text)
        check(not re.search(KEYS['FATAL'], text) and '[USB_PORT_LIMIT]' not in text and
              text.count('[KERNEL] ENTRY OK') == 1 and text.count('[XHCI] Keyboard ready') == 4 + self.lab and
              text.count('[HUB-HP] Connect on hub slot=5 port=8') == 1 + self.lab and
              text.count('[HP] Enumeration DONE.') == 1 + self.lab, 'unexpected boot, recovery or device')
        check(re.findall(r'^\[PCI\]\[END\] source=(\w+) status=COMPLETE .* omitted=0 errors=0 xhci_deferred=0$',
                         text, re.M) == ['boot', 'command'], 'PCI scan or requery')
        root_hub = '[USB_INSTANCE] hc=0 owner=131074 vector=64 port=30 slot=1 dci=0 reports=0'
        direct = '[USB_INSTANCE] hc=1 owner=131075 vector=65 port=30 slot=1 dci=3 reports='
        instances = [root_hub, direct + '4']
        pages_at_cut = [(131074, 37), (131075, 17), (131074, 50), (131075, 30)]
        for sample in self.inventories:
            instances.append(root_hub)
            if sample['storage']:
                instances.append('[USB_INSTANCE] hc=1 owner=131075 vector=65 port=14 slot=2 dci=0 reports=0')
            instances.append(direct + str(sample['reports']['3']))
            pages_at_cut.extend([(131074, 53), (131075, 33)])
        check(re.findall(r'^\[USB_INSTANCE\] .*$', text, re.M) == instances, 'wrong reported USB root')
        check(re.findall(r'^\[USB_DEVICE\].*$', text, re.M) ==
              [line for sample in self.inventories for line in sample['rows']], 'residual USB device')
        check(text.count('[USB][ATTACHED] driver=unsupported state=addressed') == 2 * self.lab,
              'unsupported attachments')
        drivers = re.findall(r'^\[USB_DRIVER\] (.*)$', text, re.M)
        check(len(drivers) == len(pages_at_cut), 'USB driver reports')
        for line, (owner, pages) in zip(drivers, pages_at_cut, strict=True):
            fields = dict(word.split('=', 1) for word in line.split())
            check(fields['state'] == 'ready' and fields['failure'] == 'none' and
                  int(fields['owner']) == owner and int(fields['generation']) == 1 and
                  int(fields['persistent']) == pages and int(fields['quarantined']) == 0 and
                  int(fields['uncertain']) == 0, 'driver state or retained pages')
        check(len(re.findall(POWER['MEM'], text, re.M)) == 1 and
              len(re.findall(r'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ', text, re.M)) == 1 and
              re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', text, re.M) == list('0123'),
              'shell command results')
        reports = {}
        if self.lab:
            identities = {f'hub{i}': (i + 1, 0x0409, 0x55aa) for i in range(DEPTH)}
            identities.update(d0=(7, 0x46f4, 1), d1=(2, 0x46f4, 1))
            identities.update({f'k{i}': (self.origin(i)[2], 0x0627, 1) for i in self.hid})
            for device, identity in identities.items():
                name = device + '.pcap'
                raw = self.changes[name] if name in self.changes else (self.folder / name).read_bytes()
                check(descriptors(raw) == {identity}, 'descriptor VID/PID or slot ' + device)
        for i, wanted in self.hid.items():
            name = f'k{i}.pcap'
            raw = self.changes[name] if name in self.changes else (self.folder / name).read_bytes()
            got = KEYS['packets'](raw)
            expected = [(self.rings[i] + 16 * n, self.origin(i)[2], packet) for n, packet in enumerate(wanted)]
            check(got == expected and got, 'wrong HID, slot or TRB ' + name)
            reports[name] = len(got)
        return reports


def launch(folder, image, firmware, lab):
    (folder / 'samples').mkdir()
    inputs = POWER['BOOT']['prepare'](folder, image, 'tree', None)
    symbols = subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10)
    (folder / 'symbols.txt').write_bytes(symbols)
    check(b'menu-directory' in (folder / 'BOOTX64.EFI').read_bytes(), 'BOOT_MENU=1 required')
    code, variables = [firmware / name for name in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd')]
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder / 'vars.fd')
    ident = str(uuid.uuid4())
    argv = command(ident, code, lab)
    save(folder / 'launch.json', dict(command=argv, uuid=ident, inputs=inputs, code=str(code), lab=lab))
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
                check('QMP' in q.receive(start + 10 * NS), 'missing QMP greeting')
                trial = Tree(folder, 'lab' if lab else 'tree', False, q, proc)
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
    check(sha(image) == inputs['disk.img'] and all(sha(p) == inputs[p.name] for p in (code, variables)),
          'changed source image or firmware')


def controls(folder, rows, replay, lab):
    refused = {}

    def reject(label, trace=rows, changes=None):
        try:
            replay(trace, changes)
        except (RuntimeError, ValueError, struct.error) as exc:
            refused[label] = str(exc)
            return
        raise RuntimeError('accepted control ' + label)

    def flip(label, path, at, mask=1):
        data = bytearray((folder / path).read_bytes())
        data[at] ^= mask
        reject(label, changes={path: bytes(data)})

    for op, name, value in [('device_add', 'port', '15.8.8.8.8.7'), ('device_del', 'id', 'k1'),
                             ('input-send-event', 'device', 'video1')]:
        index = next(n for n, row in enumerate(rows) if json.loads(row['wire']).get('execute') == op)
        msg = json.loads(rows[index]['wire'])
        msg['arguments'][name] = value
        changed = rows.copy()
        changed[index] = dict(rows[index], wire=json.dumps(msg))
        reject(op, changed)
    for label, sample, offset in [
            ('reported roots', 'boot-hc0-regs', 7), ('last root', 'root-back-hc1-ports', 29 * 16),
            ('unplugged slot', 'hub-gone-hc0-dcbaa', 6 * 8), ('hub parent', 'boot-hubs', 4 * 80 + 16),
            ('stale child', 'hub-gone-hubs', 4 * 80 + 55), ('root number', 'boot-hc0-slot1', 6),
            ('last route nibble', 'hub-back-hc0-slot6', 2), ('configuration bank', 'hub5-pages', 224),
            ('activation bank', 'root-back-k3-pages', 228), ('generation', 'hub-back-k2', 0),
            ('shell after replug', 'sixth', 2), ('lost input', 'keyboard-queue', 72),
            ('input source', 'default', 3), ('attach count', 'stats', 0)]:
        flip(label, f'samples/{sample}.bin', offset)
    stride = len((folder / 'samples/hub5-input.bin').read_bytes()) // 2
    flip('hub flag', 'samples/hub5-input.bin', stride + 3, 4)
    flip('hub port count', 'samples/hub5-input.bin', stride + 7)
    reject('wrong keyboard', changes={'k2.pcap': (folder / 'k3.pcap').read_bytes()})
    reject('truncated USB', changes={'k3.pcap': (folder / 'k3.pcap').read_bytes()[:-1]})
    log = (folder / 'console.log').read_bytes()
    reject('wrong root report', changes={'console.log': log.replace(b'port=30 slot=1', b'port=29 slot=1', 1)})
    if lab:
        for label, old, new in [
                ('keyboard VID', b'vid=0627 pid=0001', b'vid=0626 pid=0001'),
                ('hub PID', b'vid=0409 pid=55aa', b'vid=0409 pid=55ab'),
                ('wrong sibling', b'parent=5 port=7 slot=7', b'parent=4 port=7 slot=7'),
                ('reused life', b'port=8 slot=6 life=5', b'port=8 slot=6 life=3'),
                ('storage driver', b'driver=unsupported reports=0', b'driver=unsupportEd reports=0'),
                ('wrong root protocol', b'protocol=2 device_class=9', b'protocol=3 device_class=9'),
                ('wrong device class', b'protocol=2 device_class=9', b'protocol=2 device_class=0'),
                ('blocked control pipe', b'device_class=9 control_blocked=0', b'device_class=9 control_blocked=1'),
                ('SuperSpeed', b'vid=46f4 pid=0001 speed=4', b'vid=46f4 pid=0001 speed=3')]:
            check(old in log, 'missing serial mutation ' + label)
            reject(label, changes={'console.log': log.replace(old, new, 1)})
        flip('stale sibling', 'samples/clean-hubs.bin', 4 * 80 + 54)
        flip('storage route', 'samples/expanded-hc0-slot7.bin', 2)
        flip('retained storage', 'samples/clean-hc1-dcbaa.bin', 2 * 8)
        reject('swapped descriptors', changes={'d1.pcap': (folder / 'd0.pcap').read_bytes()})
    return refused


def verify(folder):
    def read(name):
        return json.loads((folder / name).read_text())
    info, process = read('launch.json'), read('process.json')
    check(not process['forced'] and process['exit'] == 0 and 0 < process['elapsed_ns'] <= 140 * NS and
          not (folder / 'qemu.log').read_bytes(), 'unclean exit')
    lab = info['lab']
    check(type(lab) is bool and info['command'] == command(info['uuid'], info['code'], lab) and
          all(sha(folder / k) == info['inputs'][k] for k in ('disk.img', 'BOOTX64.EFI', 'kernel.elf')) and
          b'menu-directory' in (folder / 'BOOTX64.EFI').read_bytes(), 'image or launch identity')
    check(subprocess.check_output(['nm', '-S', '--defined-only', folder / 'kernel.elf'], timeout=10) ==
          (folder / 'symbols.txt').read_bytes(), 'ELF symbols')
    rows = [json.loads(line) for line in (folder / 'qmp.jsonl').read_text().splitlines()]
    length = (folder / 'console.log').stat().st_size
    check(rows[-1]['ns'] <= process['elapsed_ns'], 'inconsistent VM duration')

    def replay(trace, changes=None):
        monitor = KEYS['Replay'](monitor_rows(trace), length)
        trial = Tree(folder, 'lab' if lab else 'tree', False, monitor, changes=changes)
        observed = trial.run(info['uuid'])
        reports = trial.closed()
        return observed, reports

    observed, reports = replay(rows)
    check(read('observed.json') == observed, 'live and replay differ')
    refused = controls(folder, rows, replay, lab)
    hashes = {str(p.relative_to(folder)): sha(p) for p in sorted(folder.rglob('*'))
              if p.is_file() and p != folder / 'receipt.json'}
    status = 'PASS_PLATFORM_USB_TREE_LAB' if lab else 'PASS_PLATFORM_USB_TREE'
    return dict(status=status, inputs=info['inputs'], roots_per_controller=ROOT,
                inventories=[len(x['rows']) for x in observed.get('inventories', [])],
                path=PATHS[-1], reports=reports, stats=observed['stats'], refusals=refused, hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--firmware', type=Path)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--lab', action='store_true', help='SELFTEST image, virtual storage and usbdiag')
    args = parser.parse_args()
    os.umask(0o077)
    names = ('test-platform-usb-tree.py', 'test-keyboard-paths.py', 'test-platform-power.py',
             'test-platform-boot.py', 'boot_protocol.py')
    scripts = {k: sha(HERE / k) for k in names}
    if args.replay:
        if args.image or args.output or args.firmware or args.lab:
            parser.error('use --replay DIRECTORY alone')
        root = args.replay.resolve(strict=True)
        result = dict(verify(root), scripts=scripts)
        check(json.loads((root / 'receipt.json').read_text()) == result, 'changed USB tree evidence')
        print('REPLAY', end=' ')
    else:
        if not args.image or not args.output:
            parser.error('provide --image and a new --output')
        root = args.output.resolve()
        root.mkdir(parents=True)
        try:
            launch(root, args.image, (args.firmware or Path('/usr/share/OVMF')).resolve(strict=True), args.lab)
            result = dict(verify(root), scripts=scripts)
            check(all(sha(HERE / k) == v for k, v in scripts.items()), 'scripts changed')
            save(root / 'receipt.json', result)
        except Exception as exc:
            save(root / 'refusal.json', dict(status='REFUSED', error=str(exc)))
            raise
    print(result['status'], result['path'], len(result['refusals']), sha(root / 'receipt.json'))


if __name__ == '__main__':
    main()
