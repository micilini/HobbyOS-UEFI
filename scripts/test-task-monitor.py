#!/usr/bin/env python3
"""Exercise live scheduler snapshots from a SELFTEST guest and replay the capture."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import time
import zlib

INPUT = runpy.run_path(str(Path(__file__).with_name('test-input-commands.py')))
BOOT, HOST = INPUT['BOOT'], INPUT['HOST']
require, sha = BOOT['require'], BOOT['sha']
ROLE = 'task-monitor'
COMMAND = 'tasktest monitor'
CRC, FRAME = HOST['build_command_frame'](1, COMMAND)
ENVELOPE = [f'[HARNESS][FRAME] ACCEPT seq=1 crc={CRC} len={len(COMMAND)}',
            '[HARNESS][BEGIN] seq=1', '[HARNESS][END] seq=1 status=0']


def exercise(folder, monitor, command, wait, text):
    del monitor, command, wait
    INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for events in INPUT['keys'](FRAME):
            client.input(events, time.monotonic() + 4)
            time.sleep(0.025)
        deadline = time.monotonic() + 75
        while time.monotonic() < deadline:
            log = text()
            require(not INPUT['FATAL'].search(log), 'guest fault, see console.log')
            if re.search(r'^\[HARNESS\]\[END\].*\n', log, re.M):
                return
            time.sleep(.04)
        raise TimeoutError(FRAME)
    finally:
        client.close()


def capture(args):
    args.output.mkdir(parents=True, exist_ok=False)
    args.legacy_loader, args.accel = None, 'kvm'
    args.firmware = args.firmware.resolve(strict=True)
    original = sha(args.image)

    def channels(folder, inputs):
        return ['-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off']

    guest = BOOT['run'](args, ROLE, uart=channels, exercise=exercise, usb_only=True)
    require(original == guest['inputs']['disk.img'] == sha(args.image), 'input image changed')
    (args.output/'guest.json').write_text(json.dumps(guest, indent=2)+'\n')


def verify_events(path):
    records = [json.loads(line) for line in path.read_text().splitlines()]
    requests = [{'execute': 'qmp_capabilities'}]
    requests.extend({'execute': 'input-send-event', 'arguments': {'events': events}}
                    for events in INPUT['keys'](FRAME))
    require(len(records) == 1 + 2*len(requests) and records[0]['direction'] == 'receive' and
            'QMP' in records[0]['message'], 'incomplete QMP trace')
    previous = records[0]['host_monotonic']
    for i, request in enumerate(requests, 1):
        sent, reply = records[2*i-1:2*i+1]
        tag = f'input-{i}'
        require(previous <= sent['host_monotonic'] <= reply['host_monotonic'] and
                sent['direction'] == 'send' and sent['message'] == dict(request, id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id': tag, 'return': {}},
                f'QMP event or acknowledgement mismatch {i}')
        previous = reply['host_monotonic']


NONE = 2**32-1
FIELDS = {
    'BEGIN': 'schema cpus',
    'EXEC': 'subject point id life mask slot apic sequence at runs',
    'ROW': ('subject point id life now class state on cur last end first count restricted '
            'runtime runs wait kind active exit reason'),
    'WAKE': 'subject id life wait last target published waker offered deliveries cell consumed',
    'END': 'reader rlife holder hlife occupied released gone inflight now retries error',
}
KINDS = ['BEGIN'] + 2 * (['EXEC']*2 + ['ROW']*6 + ['WAKE']) + ['END']


def checked(line):
    body, sep, crc = line.rpartition(' crc=')
    require(sep and body.isascii() and crc == f'{zlib.crc32(body.encode()):08x}', 'invalid CRC')
    return body


def parse(lines):
    require(len(lines) == len(KINDS), 'monitor record count')
    result = []
    for seq, (kind, line) in enumerate(zip(KINDS, lines)):
        header, *pairs = checked(line).split(' ')
        require(header == f'[TASK_MONITOR][{kind}]' and
                all(re.fullmatch('[a-z]+=(?:0|[1-9][0-9]{0,19})', pair) for pair in pairs),
                f'malformed record {seq}')
        row = {k: int(v) for k, v in (pair.split('=') for pair in pairs)}
        require(list(row) == ('seq run '+FIELDS[kind]).split() and len(row) == len(pairs) and
                max(row.values()) < 2**64 and row['seq'] == seq and row['run'] > 0 and
                (not seq or result[0]['run'] == row['run']), f'schema, order or run mismatch {seq}')
        result.append(row)
    return result


def verify_subject(index, block, cpus):
    before, after, *cuts, wake = block
    start, running, wait, later, resumed, exited = cuts
    allowed = {2, 3} if index else {1}
    src, dst = before['slot'], after['slot']
    require({src, dst} == allowed, 'execution did not cover the expected CPUs')
    for event in block:
        require(event['subject'] == index and event['id'] == before['id'] > 0 and
                event['life'] == before['life'] > 0, 'changed subject identity')
    for j, event in enumerate((before, after)):
        require(event['point'] == j and event['sequence'] and event['runs'] and
                event['mask'] == sum(1 << slot for slot in allowed) and
                cpus[event['slot']] == event['apic'], 'physical execution or affinity mismatch')
    require(index or before['sequence'] < after['sequence'], 'stale CPU sequence')
    require(before['run'] < before['at'] <= start['now'] and
            later['now'] < after['at'] <= resumed['now'], 'execution outside sample window')

    for j, row in enumerate(cuts):
        on, blocked, zombie = j in (0, 1, 4), j in (2, 3), j == 5
        require(row['point'] == j and row['class'] == 1 and row['restricted'] == 1 and
                row['first'] == min(allowed) and row['count'] == len(allowed), 'policy mismatch')
        require(row['on'] == on and row['cur'] == ((dst if j == 4 else src) if on else NONE) and
                row['state'] == (1 if on else 2 if blocked else 4) and
                row['exit'] == row['reason'] == zombie, 'state or current CPU mismatch')
        require(row['kind'] == row['active'] == blocked and
                row['wait'] == (wait['wait'] if j >= 2 else 0), 'wait reason or generation mismatch')
        require(row['end'] <= row['now'] and
                (row['last'] in allowed if row['end'] else row['last'] == NONE),
                'invalid last execution')
        if j:
            earlier = cuts[j-1]
            require(row['now'] > earlier['now'] and
                    all(row[k] >= earlier[k] for k in ('end', 'runtime', 'runs')),
                    'non-monotonic sample')
    require(start['runs'] == running['runs'] == before['runs'] and
            start['last'] == running['last'] and start['end'] == running['end'] and
            running['runtime']-start['runtime'] == running['now']-start['now'],
            'missing live progress')
    require(wait['wait'] and wait['last'] == src and wait['end'] >= running['now'] and
            all(wait[k] == later[k] for k in ('last', 'end', 'runtime', 'runs')),
            'progress during blocked interval')
    require(wake['waker'] == 0 and wake['last'] == src and wake['published'] == wake['target'] == dst and
            wake['offered'] in (0, 1) and (not index or wake['offered']) and
            wake['deliveries'] == 1 and wake['wait'] == wait['wait'] and
            wake['consumed'] == wake['cell'] > 0, 'stale or misrouted wake')
    require(resumed['last'] == src and resumed['end'] == wait['end'] and
            resumed['runs'] == after['runs'] == wait['runs']+1 and
            resumed['runtime'] > wait['runtime'], 'missing resumed progress or stale last CPU')
    require(exited['last'] == dst and exited['end'] >= resumed['now'], 'incomplete final interval')
    return dict(id=before['id'], life=before['life'], cpus=[src, dst], wake=wait['wait'],
                waiting_delta_ns=later['now']-wait['now'], runtime_ns=exited['runtime'])


def verify_retirement(log, identities):
    require(len(set(identities.values())) == 4 and
            len({i for i, life in identities.values()}) == 4, 'repeated worker ID')
    retired = [checked(line) for line in log.splitlines() if '[STACK_GUARD][RETIRE]' in line]
    require(len(retired) == 4, 'missing retirement')
    for name, (task, life) in identities.items():
        created = (f'[TASK][CREATE] id={task} name=monitor-{name} flags=0x0000000000000002 '
                   'class=NORMAL source=kthread')
        free = re.findall(r'^\[REAPER\] FREE id=' + str(task) +
                          r' generation=[1-9]\d* reason=NORMAL stack_bytes=16384$', log, re.M)
        stack = [body for body in retired if re.fullmatch(
            r'\[STACK_GUARD\]\[RETIRE\] slot=\d+ generation=[1-9]\d* ' +
            f'task={task} lifecycle={life} ' + r'base=[0-9a-f]{16} physical=[0-9a-f]{16} '
            r'bytes=16384 request=[1-9]\d* requested=f acknowledged=f status=COMPLETE', body)]
        require(log.splitlines().count(created) == len(free) == len(stack) == 1 and
                log.index(created) < log.index(free[0]) < log.index(stack[0]), f'retirement mismatch {name}')


def verify_console(log):
    require(not INPUT['FATAL'].search(log), 'guest fault')
    require([line for line in log.splitlines() if '[HARNESS]' in line] == ENVELOPE, 'frame mismatch')
    prefix, command = log.split(ENVELOPE[1])
    command, suffix = command.split(ENVELOPE[2])
    require('[TASK_MONITOR]' not in prefix+suffix, 'unframed observation')
    topology = re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) apic=(\d+) ', prefix, re.M)
    cpus = {int(slot): int(apic) for slot, apic in topology}
    require(len(topology) == len(set(cpus.values())) == 4 and set(cpus) == set(range(4)),
            'incomplete APIC mapping')
    rows = parse([line for line in command.splitlines() if '[TASK_MONITOR]' in line])
    begin, end = rows[0], rows[-1]
    require(begin['schema'] == 6 and begin['cpus'] == end['gone'] == 4 and
            end['inflight'] == end['error'] == 0, 'failed guest trial')
    fixed = verify_subject(0, rows[1:10], cpus)
    mobile = verify_subject(1, rows[10:19], cpus)
    require(rows[8]['now'] < rows[10]['at'] and
            rows[15]['now'] < end['occupied'] < rows[11]['at'] <= end['released'] and
            max(rows[17]['now'], end['released']) < end['now'] < begin['run'] + 20_000_000_000,
            'missing controlled migration or late observation')
    verify_retirement(command, dict(reader=(end['reader'], end['rlife']),
                                    holder=(end['holder'], end['hlife']),
                                    fixed=(fixed['id'], fixed['life']),
                                    mobile=(mobile['id'], mobile['life'])))
    return dict(fixed=fixed, mobile=mobile, snapshots=12, retired=end['gone'], retries=end['retries'])


def controls(log):
    """Keep framing and checksums valid while contradicting an independent witness."""
    lines = [line for line in log.splitlines() if '[TASK_MONITOR]' in line]
    rows = parse(lines)
    refused = []

    def reject(name, candidate):
        require(candidate != log, f'inactive negative control {name}')
        try:
            verify_console(candidate)
        except RuntimeError:
            refused.append(name)
        else:
            raise RuntimeError(f'accepted negative control {name}')

    for name, seq, key, value in (
            ('stale-identity', 6, 'life', rows[10]['life']),
            ('class', 3, 'class', 0),
            ('fixed-affinity', 4, 'count', 2),
            ('physical-slot', 10, 'apic', rows[11]['apic']),
            ('current-during-wait', 5, 'cur', 1),
            ('wrong-wait-kind', 14, 'kind', 2),
            ('wait-generation', 18, 'wait', rows[14]['wait'] + 1),
            ('duplicate-wake', 9, 'deliveries', 2),
            ('old-cell', 18, 'consumed', 0),
            ('misrouted-wake', 18, 'published', rows[10]['slot']),
            ('stalled', 4, 'runtime', rows[3]['runtime']),
            ('running-during-wait', 15, 'runtime', rows[14]['runtime'] + 1),
            ('missing-migration', 11, 'slot', rows[10]['slot']),
            ('current-as-last', 16, 'last', rows[11]['slot']),
            ('false-progress', 16, 'end', rows[15]['now']),
            ('stale-exit', 17, 'end', rows[16]['end']),
            ('missing-holder', 19, 'occupied', rows[11]['at']),
            ('incomplete-reap', 19, 'gone', 3)):
        line = lines[seq]
        body = checked(line).replace(f' {key}={rows[seq][key]}', f' {key}={value}')
        reject(name, log.replace(line, f'{body} crc={zlib.crc32(body.encode()):08x}'))
    reject('crc', log.replace(lines[0], lines[0]+'0'))
    reject('missing-sample', log.replace(lines[6], ''))
    retire = next(line for line in log.splitlines() if line.startswith('[STACK_GUARD][RETIRE]') and
                  f" task={rows[10]['id']} lifecycle=" in line)
    reject('missing-retirement', log.replace(retire, ''))
    partial = checked(retire).replace('acknowledged=f', 'acknowledged=7')
    reject('missing-cpu-ack', log.replace(retire, f'{partial} crc={zlib.crc32(partial.encode()):08x}'))
    return refused


def replay(folder):
    root = folder/ROLE
    guest = json.loads((folder/'guest.json').read_text())
    require(guest['role'] == ROLE and guest['qemu_exit'] == 0 and
            guest['serial_sha256'] == sha(root/'console.log') and
            guest['launch_sha256'] == sha(root/'launch.json'), 'guest identity mismatch')
    launch = json.loads((root/'launch.json').read_text())
    argv = launch['command']
    require(launch['inputs'] == guest['inputs'] and 'usb-kbd,bus=xhci.0' in argv and
            argv[argv.index('-machine')+1] == 'q35,accel=kvm,i8042=off' and
            argv[argv.index('-smp')+1] == '4' and argv[argv.index('-serial')+1] == 'file:console.log',
            'unexpected machine or input route')
    for name in ('kernel.elf', 'BOOTX64.EFI', 'disk.img'):
        require(sha(root/name) == guest['inputs'][name], f'changed {name}')
    require({p.name: sha(p) for p in root.glob('*.bin')} == guest['captures'], 'changed readback')
    verify_events(root/'events.jsonl')
    log = (root/'console.log').read_text(encoding='ascii', errors='replace')
    BOOT['verify_log'](ROLE, log.split('[HARNESS]', 1)[0])
    result = verify_console(log)
    return dict(status='PASS', **result, refused=controls(log),
                serial_sha256=guest['serial_sha256'], events_sha256=sha(root/'events.jsonl'),
                image_sha256=guest['inputs']['disk.img'])


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout', type=int, default=90, help='Boot deadline in seconds')
    args = parser.parse_args()
    if args.replay is None:
        require(args.image and args.output, 'provide --image and --output')
        capture(args)
        result = replay(args.output)
        (args.output/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    else:
        require(args.image is None and args.output is None, 'use --replay alone')
        result = replay(args.replay)
        require(result == json.loads((args.replay/'receipt.json').read_text()), 'receipt mismatch')
    print(json.dumps(result, sort_keys=True))


if __name__ == '__main__':
    main()
