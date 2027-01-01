#!/usr/bin/env python3
"""Run the laboratory input and modal commands on a USB-only Q35 guest."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import time

HERE = Path(__file__).resolve().parent
BOOT = runpy.run_path(str(HERE / 'test-platform-boot.py'))
HOST = runpy.run_path(str(HERE / 'foundation-qemu.py'))
require, sha = BOOT['require'], BOOT['sha']
ROLE = 'input-commands'
# The eight-entry overflow fixture is separate from the live keyboard and
# modal queues. The latter receive 10,000 events via inputtest keyboard.
COMMANDS = (
    ('taskdiag input', None),
    ('inputtest full', '[INPUTTEST][FULL] PASS attempted=10000 accepted=8 dropped=9992 count=8'),
    ('inputtest queue', '[INPUTTEST][QUEUE] PASS capacity=8 wrap=1 drops=1 order=1'),
    ('inputtest mixed', '[INPUTTEST][MIXED] PASS chars=1024 specials=1024 order=1'),
    ('inputtest drain', '[INPUTTEST][DRAIN] PASS popped=73 drained=183 phantom=0 real_wakes=1'),
    ('inputtest producers', '[INPUTTEST][PRODUCERS] PASS accepted=100000 consumed=100000 chars=50000 '
     'specials=50000 last_sequence=100000 sequence_gaps=0 duplicates=0 regressions=0'),
    ('inputtest keyboard', '[INPUTTEST][KEYBOARD] PASS injected=10000 accepted=10000 routed=10000 '
     'consumed=10000 phantom=0'),
    ('inputtest transitions 64', '[INPUTTEST][TRANSITIONS] PASS cycles=64'),
    ('modaltest input-token', '[MODALTEST][INPUT_TOKEN] PASS delivered=1 wrong_consumed=0'),
    ('modaltest stale-token', '[MODALTEST][STALE_TOKEN] PASS old_rejected=1 new_preserved=1'),
    ('inputtest check', '[INPUTTEST][CHECK] PASS default_count=0 modal_count=0 keyboard_count=0 '
     'phantom=0 route_mismatch=0 violations=0'),
    ('modaltest check', '[MODALTEST][CHECK] PASS state=INACTIVE contexts=0 quarantine=0 duplicates=0 violations=0'),
    ('taskdiag input', None),
)
FATAL = re.compile(r'PANIC|\[EXCEPTION\]|\b(?:FAIL|FAILED|SKIP|ERROR|REJECT|REPLAY)\b')


def frames():
    for seq, (command, expected) in enumerate(COMMANDS, 1):
        crc, frame = HOST['build_command_frame'](seq, command)
        yield (seq, frame, expected, [f'[HARNESS][FRAME] ACCEPT seq={seq} crc={crc} len={len(command)}',
                                     f'[HARNESS][BEGIN] seq={seq}', f'[HARNESS][END] seq={seq} status=0'])


def keys(frame):
    for key in (*frame, 'ret'):
        for down in (True, False):
            yield HOST['qmp_key_events'](key, down)


def diagnostics(rows, sent, final):
    # The shell may execute taskdiag before the Enter release arrives.
    # No additional key report, retry, or repeated press is expected.
    require(len(rows) == 3, 'diagnostic record count')
    # One keyboard injection session, 64 transitions, one token session,
    # and two sessions in the stale-token check. One tail every 16 cycles.
    sessions = 68 if final else 0
    modal = 10000 + 2 * 64 + 1 if final else 0
    tail = 4 if final else 0
    route = (f'[TASKDIAG][INPUT] PASS route=DEFAULT generation={1+2*sessions} '
             f'dispatch_sequence={sent+modal} default_depth=0 modal_depth=0 '
             f'default_push={sent} default_pop={sent} default_drain={sessions} '
             f'modal_push={modal} modal_pop={modal-tail} modal_drain={2*sessions} '
             f'default_drop=0 modal_drop=0 default_routed={sent} modal_routed={modal} '
             f'typed_ahead_drops=0 modal_tail_drops={tail} transition_failures=0')
    require(rows[0] == route, f'router accounting mismatch {rows[0]} vs {route}')
    keyboard = (f'[TASKDIAG][KEYBOARD] usb_attach=1 usb_detach=0 usb_reports={{}} '
                f'usb_invalid=0 usb_stale=0 usb_events={sent} usb_repeats=0 usb_drops=0 '
                'ps2_bytes=0 ps2_invalid=0 ps2_events=0 ps2_repeats=0 ps2_drops=0')
    require(rows[1] in (keyboard.format(sent*2-1), keyboard.format(sent*2)), 'keyboard accounting mismatch')
    loss = re.fullmatch(r'\[TASKDIAG\]\[INPUT-LOSS\] fifo_depth=0 fifo_peak=([1-9][0-9]*) '
                        r'fifo_full=0 fifo_stale_push=0 fifo_stale_pop=0 route_stale=0 '
                        r'default_stale_push=0 default_stale_pop=0 modal_stale_push=0 modal_stale_pop=0',
                        rows[2])
    require(loss and int(loss[1]) <= 512, 'FIFO overflow, stale input or missing census')


def verify_console(data):
    require(not FATAL.search(data), 'guest fault or unexecuted case')
    BOOT['verify_log'](ROLE, data.split('[HARNESS]', 1)[0])
    lines = data.splitlines()
    positions = [i for i, line in enumerate(lines) if '[HARNESS]' in line]
    require(len(positions) == len(COMMANDS)*3, 'missing, extra or repeated frame')
    reports = ('[TASKDIAG]', '[INPUTTEST]', '[MODALTEST]')
    observed = [i for i, line in enumerate(lines) if any(tag in line for tag in reports)]
    matched = []
    sent = len('mem\ncpu\n')  # The boot collector verifies these via the same USB keyboard.
    for seq, frame, expected, envelope in frames():
        a, b, e = positions[(seq-1)*3:seq*3]
        require([lines[a], lines[b], lines[e]] == envelope, f'frame checksum, order or return status {seq}')
        sent += len(frame) + 1
        indices = [i for i in observed if b < i < e]
        matched.extend(indices)
        rows = [lines[i] for i in indices]
        if expected is None:
            diagnostics(rows, sent, seq == len(COMMANDS))
        else:
            require(rows == [expected], f'unexpected command result {seq} {rows}')
    require(matched == observed, 'out-of-frame results')
    return sent


def verify_qmp(records):
    expected = [{'execute': 'qmp_capabilities'}]
    for _, frame, *_ in frames():
        expected.extend({'execute': 'input-send-event', 'arguments': {'events': events}}
                        for events in keys(frame))
    require(len(records) == 1 + 2*len(expected) and records[0]['direction'] == 'receive' and
            'QMP' in records[0]['message'], 'incomplete QMP trace')
    previous = records[0]['host_monotonic']
    for i, request in enumerate(expected, 1):
        sent, reply = records[2*i-1:2*i+1]
        tag = f'input-{i}'
        require(previous <= sent['host_monotonic'] <= reply['host_monotonic'] and
                sent['direction'] == 'send' and sent['message'] == dict(request, id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id': tag, 'return': {}},
                f'QMP event or acknowledgement mismatch {i}')
        previous = reply['host_monotonic']


def wait_for_retirement(text, origin, names):
    # taskdiag emits by field. Let earlier temporary workers finish their
    # serial output before starting the next frame. Never repair a torn row.
    started = re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=([^ ]+) ', text()[origin:], re.M)
    workers = [(i, name) for i, name in started if name in names]
    require(sorted(name for i, name in workers) == sorted(names), 'missing worker creation')
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        segment = text()[origin:]
        require(not FATAL.search(segment), 'guest fault during retirement')
        if all(re.search(r'^\[STACK_GUARD\]\[RETIRE\] [^\n]* task=' + i +
                         r' [^\n]* status=COMPLETE crc=[0-9a-f]{8}\n', segment, re.M)
               for i, name in workers):
            return
        time.sleep(.05)
    raise TimeoutError(f'missing worker retirement {workers}')


def exercise(folder, monitor, command, wait, text):
    del monitor, command, wait
    wait_for_retirement(text, 0, ['usb-activation'])
    workers = {
        'inputtest drain': ['input-drain-waiter'],
        'inputtest producers': ['input-consumer-test', 'input-producer-a', 'input-producer-b'],
        'modaltest input-token': ['modaltest-ui'],
        'modaltest stale-token': ['modaltest-ui', 'modaltest-ui'],
    }
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        qmp = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for seq, frame, expected, envelope in frames():
            start = len(text())
            for events in keys(frame):
                qmp.input(events, time.monotonic() + 4)
                time.sleep(0.025)
            deadline = time.monotonic() + (130 if expected and 'PRODUCERS' in expected else 90)
            while time.monotonic() < deadline:
                segment = text()[start:]
                require(not FATAL.search(segment), f'guest refused {frame}')
                if '\n[HARNESS][END]' in segment and segment.endswith('\n'):
                    records = [s for s in segment.splitlines() if '[HARNESS]' in s]
                    require(records == envelope, f'frame mismatch {records}')
                    print(f'completed {seq} {COMMANDS[seq-1][0]}', flush=True)
                    break
                time.sleep(0.04)
            else:
                raise TimeoutError(frame)
            names = workers.get(COMMANDS[seq-1][0])
            if names:
                wait_for_retirement(text, start, names)
        verify_console(text())
    finally:
        qmp.close()


def replay(folder):
    row = json.loads((folder / 'guest.json').read_text())
    root = folder / ROLE
    require(row['role'] == ROLE and row['qemu_exit'] == 0 and
            row['serial_sha256'] == sha(root/'console.log') and
            row['launch_sha256'] == sha(root/'launch.json'), 'guest identity mismatch')
    launch = json.loads((root/'launch.json').read_text())
    command = launch['command']
    require(launch['inputs'] == row['inputs'] and
            command[command.index('-machine')+1] == 'q35,accel=kvm,i8042=off' and
            'usb-kbd,bus=xhci.0' in command and command[command.index('-serial')+1] == 'file:console.log',
            'unexpected input route')
    for name in ('kernel.elf', 'BOOTX64.EFI'):
        require(sha(root/name) == row['inputs'][name], f'{name} changed')
    sent = verify_console((root/'console.log').read_text(encoding='ascii', errors='replace'))
    verify_qmp([json.loads(line) for line in (root/'events.jsonl').read_text().splitlines()])
    return dict(status='PASS', commands=len(COMMANDS), usb_events=sent, test_queue_drops=9992,
                concurrent_events=100000, keyboard_modal_events=10000, modal_sessions=68,
                deliberate_tail_drains=4, serial_sha256=row['serial_sha256'],
                events_sha256=sha(root/'events.jsonl'), image_sha256=row['inputs']['disk.img'])


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout', type=int, default=90, help='Boot deadline in seconds')
    args = parser.parse_args()
    if args.replay is not None:
        require(args.image is None and args.output is None, 'use --replay alone')
        result = replay(args.replay)
        require(result == json.loads((args.replay/'receipt.json').read_text()), 'receipt mismatch')
    else:
        require(args.image and args.output, 'provide --image and --output')
        args.output.mkdir(parents=True, exist_ok=False)
        args.legacy_loader, args.accel = None, 'kvm'
        args.firmware = args.firmware.resolve(strict=True)
        original = sha(args.image)
        def channels(folder, inputs):
            return ['-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off']
        row = BOOT['run'](args, ROLE, uart=channels, exercise=exercise, usb_only=True)
        require(original == row['inputs']['disk.img'] == sha(args.image), 'input image changed')
        (args.output/'guest.json').write_text(json.dumps(row, indent=2)+'\n')
        result = replay(args.output)
        (args.output/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
