#!/usr/bin/env python3
"""Check HMP P6 captures of the animated boot and enforce the transition order."""
import argparse
import hashlib
import json
from pathlib import Path
import re


def need(ok, label):
    if not ok:
        raise ValueError(label)


def verify(folder, cpus):
    log = (folder / 'qemu-serial.log').read_bytes()
    markers = [b'[GRAPHICS][LOADING] BEGIN', b'[GRAPHICS][LOADING] END',
               b'[GRAPHICS][SPLASH] BEGIN', b'[GRAPHICS][SPLASH] CLEAR',
               b'[GRAPHICS][SPLASH] FADE_IN progress=100', b'[GRAPHICS][SPLASH] HOLD',
               b'[GRAPHICS][SPLASH] FADE_OUT progress=0',
               b'[GRAPHICS][SPLASH] COMPLETE result=COMPLETE console_suspended=0',
               b'stage=TERMINAL_TRANSITION', b'[BOOT][SHELL_READY] PASS',
               f'[BOOT][RUNTIME_READY] PASS cpus={cpus}/{cpus} '.encode()]
    last = -1
    for marker in markers:
        need(log.count(marker) == 1 and log.index(marker) > last, marker)
        last = log.index(marker)
    report, = re.findall(rb'\[LOADING\] END ([^\r\n]+)', log)
    stats = dict((k, int(v)) for k, v in (s.split('=') for s in report.decode().split()))
    release, = re.findall(rb'stage=CPU_RELEASE monotonic_ms=(\d+) clockevent_ticks=0', log)
    need(stats['frames'] > 1 and int(release) == stats['release_ms'], 'release')
    pixels = {}
    head = []
    dims = None
    for name in ('start', 'aps', 'time', 'pci', 'logo', 'terminal'):
        capture = (folder / (name + '.ppm')).read_bytes()
        magic, geometry, maximum, data = capture.split(b'\n', 3)
        w, h = map(int, geometry.split())
        need(magic == b'P6' and maximum == b'255' and len(data) == w*h*3, 'P6')
        need(dims in (None, (w, h)), 'mode change')
        dims = (w, h)
        pixels[name] = hashlib.sha256(capture).hexdigest()
        x, y = (w-56)//2, h-h//6-28
        tile = b''.join(data[(j*w+x)*3:(j*w+x+56)*3] for j in range(y, y+56))
        if name == 'logo':
            need(not tile.strip(b'\0') and data.strip(b'\0'), 'logo stage')
            need(data[(h//2-1)*w*3:(h//2+1)*w*3].strip(b'\0'), 'logo center')
        elif name == 'terminal':
            need(len(set(data)) > 1 and pixels[name] != pixels['logo'], 'terminal')
        else:
            need(tile[::3] == tile[1::3] == tile[2::3] and max(tile) == 255, 'white')
            need(data.count(0) - tile.count(0) == len(data) - len(tile), 'outside spinner')
            head.append(tile)
    need(len(set(head)) > 1, 'no movement')
    return dict(status='PASS', cpus=cpus, resolution=dims, distinct=len(set(head)),
                timing=stats, frames=pixels)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('directory', type=Path)
    parser.add_argument('--cpus', required=True, type=int)
    args = parser.parse_args()
    print(json.dumps(verify(args.directory, args.cpus), indent=2))
