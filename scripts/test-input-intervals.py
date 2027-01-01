#!/usr/bin/env python3
"""Replay keyboard interference intervals or exercise their actual C recorder."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = Path('kernel/src/core')
SLOTS, DETAIL_NS, CAPACITY = 4, 8192, 32768
HEADER = (16 + 128) * 8
LANE = 48*8 + 4*DETAIL_NS*4 + CAPACITY*32
SIZE = HEADER + SLOTS*LANE
KINDS = ('masked', 'acquire', 'hold', 'try_miss', 'tlb_local', 'cache_local',
         'tlb_request', 'cache_request')
BOUNDARIES = ('masked_left', 'masked_right', 'held_left', 'held_right',
              'pair_left', 'pair_right', 'request_left')


def check(condition, why):
    if not condition:
        raise ValueError(why)


def metrics(dist):
    n = sum(dist.values())
    # The IRQ budget is strict. Retain the original count of strictly
    # longer spans and report equality in the inclusive series as well.
    above = sum(f for t, f in dist.items() if t > 50_000)
    out = dict(n=n, total=sum(t*f for t, f in dist.items()), median=None, p99=None,
               maximum=max(dist, default=None), above_50us=above,
               at_or_above_50us=above+dist.get(50_000, 0))
    if n:
        count = 0
        for t, f in sorted(dist.items()):
            count += f
            if count*2 >= n and out['median'] is None:
                out['median'] = t
            if count*100 >= n*99:
                out['p99'] = t
                break
    return out


def correlate(rows, windows, begin, end):
    """Temporal overlap of detailed spans. Nested spans must not be added."""
    out = []
    rows = sorted(rows)
    for a, b in windows:
        check(begin <= a < b <= end, 'key window')
        witnesses = {}
        for start, stop, slot, k, identifier, info in rows:
            if start >= b:
                break
            if stop <= a:
                continue
            duration = min(b, stop) - max(a, start)
            if duration <= 0:
                continue
            per_slot = witnesses.setdefault(str(slot), {})
            row = per_slot.setdefault(KINDS[k], dict(n=0, overlap_ns=0))
            row['n'] += 1
            if duration > row['overlap_ns']:
                row.update(overlap_ns=duration, begin=start, end=stop, identity=identifier, info=info)
        out.append(witnesses)
    return out


def reconcile(slots, requests, targets):
    check(requests.keys() == targets.keys(), 'missing request or target')
    sent_calls = Counter()
    for generation, (a, b, k, info) in requests.items():
        operation = info & 255
        mask, sent = (info >> 8) & 255, info >> 16
        check(mask == (1 << slots)-1 and not sent & ~mask, 'target set')
        observed = targets[generation]
        check(len(observed) == slots, 'incomplete target set')
        for slot, (x, y, kind, detail) in observed.items():
            vector = detail >> 8
            remote = bool(sent & (1 << slot))
            check(a <= x <= y <= b and k == kind+2 and operation == detail & 255,
                  'request/target chronology or type')
            check(vector == (225 if remote else 0), 'IPI delivery')
            sent_calls[KINDS[kind]] += remote
    return {key: sent_calls[key] for key in KINDS[4:6]}


def decode(raw, windows):
    check(len(raw) == SIZE, 'interval size')
    magic, schema, size, slots, source, epoch, threshold, capacity, first, last, cpu0, cpu1, \
        complete, fault, zero, one = struct.unpack_from('<16Q', raw)
    check((magic, schema, size, source, epoch, threshold, capacity) ==
          (0x494e54564c4e5331, 1, SIZE, 2, 2, DETAIL_NS, CAPACITY), 'interval schema or clock')
    check(0 < first < last and 0 < slots <= SLOTS and cpu0 < slots and cpu1 < slots and
          complete == 1 and not (fault or zero or one), 'interval status')
    calibration = struct.unpack_from('<128Q', raw, 128)
    check(min(calibration) > 0, 'calibration')
    samples = [Counter() for _ in KINDS]
    lanes, detail_rows, requests, targets = [], [], {}, {}
    for cpu in range(slots):
        loc = HEADER + cpu*LANE
        fields = struct.unpack_from('<48Q', raw, loc)
        ready, reads, start, end, v0, v1, invalid, lost, n = fields[:9]
        cuts = dict(zip(BOUNDARIES, fields[9:16]))
        check(ready == 1 and reads and first <= start <= end <= last and
              0 < v0 <= 0xffffffff and 0 < v1 <= 0xffffffff and not (v0 & 1 or v1 & 1),
              'CPU clock')
        check(not (invalid or lost) and n <= CAPACITY and cuts['masked_left'] <= 1 and
              cuts['masked_right'] <= 1 and cuts['held_right'] <= 32 and not any(fields[40:]),
              'invalid or dropped')
        check(not cuts['request_left'], 'request at left boundary')
        dists = [Counter() for _ in KINDS]
        pos = loc + 48*8
        for k in range(4):
            hist = struct.unpack_from(f'<{DETAIL_NS}I', raw, pos)
            dists[k].update({duration: count for duration, count in enumerate(hist) if count})
            pos += 4*DETAIL_NS
        last_mask, last_hook = 0, 0
        for i in range(n):
            a, b, identity, k, info = struct.unpack_from('<QQQII', raw, pos + 32*i)
            check(k < len(KINDS) and first <= a <= b <= end, 'duration')
            if k < 4:
                check(a >= start and b-a >= DETAIL_NS and info == 0, 'short detail')
                if k == 0:
                    check(a >= last_mask and (identity == 0 or 32 <= identity <= 255), 'masked witness')
                    last_mask = b
                else:
                    check(identity and identity % 8 == 0, 'lock address')
            else:
                op = info & 255
                check(identity and op in ((3, 5) if k & 1 else (1,)), 'operation')
                if k < 6:
                    check(a >= start and cpu not in targets.setdefault(identity, {}), 'duplicate target')
                    targets[identity][cpu] = (a, b, k, info)
                else:
                    check(identity not in requests, 'duplicate request')
                    requests[identity] = (a, b, k, info)
            # Request endpoints are taken before the publication hook. A
            # preemption between the two may have published a later event.
            if k < 6:
                check(b >= last_hook, 'out of order')
                last_hook = b
            dists[k][b-a] += 1
            detail_rows.append((a, b, cpu, k, identity, info))
        check(not any(raw[pos+32*n:loc+LANE]), 'unused detail')
        by_kind = {}
        for k, values in enumerate(dists):
            m = metrics(values)
            check((m['n'], m['maximum'] or 0, m['total']) ==
                  (fields[16+k], fields[24+k], fields[32+k]), 'counter mismatch')
            by_kind[KINDS[k]] = m
            samples[k].update(values)
        check(reads >= sum(fields[16:24]) and
              fields[17] <= fields[18] + cuts['held_right'] <=
              fields[17] + cuts['pair_left'], 'hold balance')
        lanes.append(dict(cpu=cpu, ns=[start, end], versions=[v0, v1], reads=reads,
                          rows=n, cuts=cuts, metrics=by_kind))
    check(not any(raw[HEADER+slots*LANE:]), 'unadmitted CPU')
    remote = reconcile(slots, requests, targets)
    combined = {name: metrics(hist) for name, hist in zip(KINDS, samples)}
    longest = {}
    for a, b, slot, k, identity, info in detail_rows:
        kind = KINDS[k]
        if kind not in longest or b-a > longest[kind]['ns']:
            longest[kind] = dict(cpu=slot, begin=a, end=b, ns=b-a, identity=identity, info=info)
    return dict(schema=schema, slots=slots, source=source, epoch=epoch, begin=first, end=last,
                lost=0, invalid=0, detail_ns=threshold, rows=len(detail_rows), cpus=lanes,
                metrics=combined, longest=longest, remote=remote, stamp_ns=metrics(Counter(calibration)),
                overlap=correlate(detail_rows, windows, first, last),
                sha256=hashlib.sha256(raw).hexdigest())


def read_intervals(path, windows=()):
    return decode(Path(path).read_bytes(), windows)


def challenge(raw):
    """Check semantic refusals independently of the receipt and the file hash."""
    a = HEADER
    mask = HEADER + 48*8 + 4*DETAIL_NS*4
    remote = mask + LANE
    targets = (mask + 7*32, remote)
    changes = [
        ('bad-clock', 4*8, 1), ('bad-epoch', 5*8, 4),
        ('unsealed', 12*8, 0), ('fault', 13*8, 1),
        ('slot', 10*8, 2), ('stamp', 16*8, 0),
        ('pending', a, 0), ('odd-version', a+4*8, 3),
        ('invalid', a+6*8, 1), ('overflow', a+7*8, 1),
        ('row-limit', a+8*8, CAPACITY+1), ('partial', a+15*8, 1),
        ('count', a+16*8, 9), ('maximum', a+24*8, 50000),
        ('total', a+32*8, 0), ('short', a+48*8, 7),
        ('backwards', mask+8, 0), ('vector', mask+16, 5),
        ('lock', mask+3*32+16, 1), ('trailing', a+LANE-8, 1),
        ('unadmitted', a+2*LANE, 1),
        ('orphan', targets[0]+16, 19),
        ('wrong-ipi', targets[1]+24, (1 << 32) | 4),
        ('wrong-tag', targets[1]+16, 1 << 32),
        ('wrong-mask', targets[0]+32+24, (0x020101 << 32) | 6),
        ('duplicate', targets[0]+3*32+16, 1),
    ]
    refused = []
    for name, offset, value in changes:
        data = bytearray(raw)
        check(struct.unpack_from('<Q', data, offset)[0] != value, name)
        struct.pack_into('<Q', data, offset, value)
        try:
            decode(data, ())
        except ValueError:
            refused.append(name)
        else:
            raise ValueError('accepted ' + name)
    for name, data, windows in [('truncated', raw[:-1], []), ('early', raw, [(1, 20)]),
                                ('zero-length', raw, [(20001, 20001)])]:
        try:
            decode(data, windows)
        except ValueError:
            refused.append(name)
        else:
            raise ValueError('accepted '+name)
    return refused


READER = CORE/'clocksource.c'
RECORDER = CORE/'input_intervals.c'
HOST = Path('scripts/input-intervals-host.c')
PVCLOCK = CORE/'pvclock.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = ('positive', 'time', 'zones', 'a-overflow', 'b-backward', 'c-stopped', 'd-overlap',
         'e-target', 'f-mask', 'g-held', 'h-drain', 'i-migration', 'j-slot', 'k-order',
         'l-unreadable', 'm-opening')
CALIBRATE = 'bool valid = input_intervals_stamp(&a, &one) && input_intervals_stamp(&b, &two);'
MUTATIONS = (
    ('pair', RECORDER,
     'uint64_t flags = local_save();\n        '+CALIBRATE+'\n        local_restore(flags);',
     CALIBRATE, 'i-migration', 'paired'),
    ('offset', RECORDER, 'if (one != two) return refuse_start("calibration-cpu");',
     'if (one == UINT32_MAX || two == UINT32_MAX) return refuse_start("calibration-cpu");',
     'j-slot', 'calibration_refusal'),
    ('diagnostic', RECORDER, 'refuse_start("calibration-source");',
     'refuse_start("opening-source");', 'l-unreadable', 'calibration_reason'),
    ('epoch', READER, 'clocksource_epoch() != 2)', '!clocksource_epoch())', 'time', 'epoch'),
    ('tearing', READER, 'if (__atomic_load_n(&src->version, __ATOMIC_ACQUIRE) != v) continue;',
     '(void)0;', 'time', 'version'),
    ('no-anchor', READER, 'if (error > CLOCKSOURCE_ANCHOR_ERROR_NS + (delta >> 32) + 1) return false;',
     '(void)error;', 'time', 'anchor'),
    ('publish-on-fail', RECORDER, 'if (ok) {\n        *ns = now;', 'if (!ok) *slot = cpu;\n    if (ok) {\n        *ns = now;',
     'time', 'epoch'),
    ('nested', RECORDER, 'if (!(flags & 512u) || !enabled()) return;', 'if (!enabled() && flags) return;',
     'positive', 'mask'),
    ('threshold', RECORDER, 'kind < TLB_LOCAL && ns < DETAIL_NS',
     'kind < TLB_LOCAL && ns < DETAIL_NS - 1', 'positive', 'mask'),
    ('try', RECORDER, 'success ? ACQUIRE : TRY_MISS', 'ACQUIRE', 'positive', 'locks'),
    ('reordered', RECORDER, 's->owner[i-1] = s->owner[--s->held];', '--s->held;', 'positive', 'locks'),
    ('lost', RECORDER, '} else ++l->lost;', '} else (void)0;', 'a-overflow', 'overflow'),
    ('clock-order', RECORDER, '*ns < l->last ||', '', 'b-backward', 'backward'),
    ('alias-cpu', RECORDER, 'slot != local_slot() ||', 'slot >= MAX_SLOTS ||', 'e-target', 'wrong_target'),
    ('sent', RECORDER, '(sent & ~targets) ||', '', 'f-mask', 'wrong_mask'),
    ('right-edge', RECORDER, 'l->pair_right = s->pairs;', 'l->pair_right = 0;', 'zones', 'edges'),
    ('early-close', RECORDER, 'if (slot == c->slots) {', 'if (slot <= c->slots) {', 'h-drain', 'refuse_seal'),
)


def replay(folder):
    def load(label):
        return json.loads((folder/(label+'.json')).read_text())

    def verify(label, expected=b'', reason=None):
        row = load(label)
        err = f'INPUT_INTERVALS_FAIL {reason}\n'.encode() if reason else b''
        check(row['status'] == int(bool(reason)) and (folder/(label+'.stderr')).read_bytes() == err,
              'diagnostic '+label)
        check((folder/(label+'.stdout')).read_bytes() == expected, 'output '+label)

    hashes = load('sources')
    check(all(hashlib.sha256((ROOT/k).read_bytes()).hexdigest() == v for k, v in hashes.items()),
          'source drift')
    expected = None
    for name in MODES:
        verify(name+'-build')
        for case in CASES:
            verify(name+'-'+case, b'PASS input intervals\n')
        raw = (folder/(name+'.bin')).read_bytes()
        if expected is None:
            expected = raw
        check(raw == expected, 'mode mismatch')
    for name, _, _, _, _, reason in MUTATIONS:
        verify(name+'-build')
        verify(name, reason=reason)
    report = decode(expected, [(129538, 129638), (140000, 152500)])
    boundary = metrics(Counter([49_999, 50_000, 50_000, 50_001]))
    check(boundary['above_50us'] == 1 and boundary['at_or_above_50us'] == 3, 'IRQ budget')
    check(report['metrics']['masked'] == dict(n=11, total=125979, median=149, p99=50001,
          maximum=50001, above_50us=1, at_or_above_50us=2)
          and report['remote'] == dict(tlb_local=1, cache_local=2)
          and report['overlap'][0]['0']['acquire']['overlap_ns'] == 100
          and report['overlap'][1]['1']['tlb_local']['overlap_ns'] == 63, 'clock or overlap truth')
    return dict(status='PASS', executions=len(CASES)*len(MODES),
                mutants=[x[0] for x in MUTATIONS], refusals=challenge(expected), report=report)


def run(folder):
    folder.mkdir(parents=True)
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-O2', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fno-builtin', '-no-pie',
             '-Wl,--gc-sections', '-ffunction-sections', '-fdata-sections', '-DHOBBYOS_SELFTEST=1',
             '-DHOBBYOS_INPUT_TIMING=1', '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_LOCK_VALIDATOR=0',
             '-DINPUT_INTERVALS_HOST=1', '-DIRQ_LATENCY_HOSTED_CLOCK=1', '-iquote', str(CORE)]
    deps = subprocess.check_output([*flags, '-MM', '-MT', 'unit', HOST, PVCLOCK],
                                   cwd=ROOT, env=env, text=True)
    files = {(ROOT/p).resolve().relative_to(ROOT) for p in deps.split() if p.endswith(('.h', '.c'))}
    files.add(Path(__file__).resolve().relative_to(ROOT))
    check({READER, RECORDER, HOST, PVCLOCK} <= files, 'dependencies')
    hashes = {str(f): hashlib.sha256((ROOT/f).read_bytes()).hexdigest() for f in sorted(files)}
    (folder/'sources.json').write_text(json.dumps(hashes, indent=2)+'\n')

    def execute(label, command, reason=None):
        argv = list(map(str, command))
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (folder/(label+'.stdout')).write_bytes(result.stdout)
        (folder/(label+'.stderr')).write_bytes(result.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=argv, status=result.returncode))+'\n')
        check(result.returncode == int(bool(reason)), label+': '+result.stderr.decode()[-400:])

    for name, options in MODES.items():
        binary = folder/name
        execute(name+'-build', [*flags, *options, HOST, PVCLOCK, '-o', binary])
        for case in CASES:
            execute(name+'-'+case, [binary, case, folder/(name+'.bin')])
    for name, unit, old, new, case, reason in MUTATIONS:
        source = (ROOT/unit).read_text()
        check(source.count(old) == 1, 'ambiguous mutation '+name)
        path = folder/(name+'.c')
        path.write_text(source.replace(old, new))
        macro = 'READER_SOURCE' if unit == READER else 'OBSERVER_SOURCE'
        binary = folder/name
        execute(name+'-build', [*flags, f'-D{macro}="{path}"', HOST, PVCLOCK, '-o', binary])
        execute(name, [binary, case, folder/(name+'.bin')], reason)
    result = replay(folder)
    (folder/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    arg = parser.add_mutually_exclusive_group(required=True)
    arg.add_argument('--output', type=Path)
    arg.add_argument('--replay', type=Path)
    arg.add_argument('--read', type=Path)
    args = parser.parse_args()
    if args.read:
        print(json.dumps(read_intervals(args.read), indent=2))
    else:
        if args.output:
            result = run(args.output.resolve())
        else:
            result = replay(args.replay.resolve())
            check(result == json.loads((args.replay/'receipt.json').read_text()), 'receiver mismatch')
        print('INPUT_INTERVALS PASS', result['executions'], len(result['mutants']), len(result['refusals']))
