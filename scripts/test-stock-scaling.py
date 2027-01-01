#!/usr/bin/env python3
"""Measure empty per-CPU allocator stocks and inventory one full-capacity kernel ELF.

The host activates N contiguous logical slots sequentially. Its wall and thread
CPU samples include userspace IRQ/lock seams, not inter-CPU contention. Only the
separate counted builds instrument reads. No kernel capacity flags are changed.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
from statistics import median
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = 'scripts/stock-scaling.c'
MEM = Path('kernel/src/memory')
LIMIT = 2048
SLOTS = (1, 4, 24, *(k+d for k in (32, 64, 128, 256, 512, 1024) for d in (-1, 0, 1)), 2047, 2048)
MODES = {'count': ['-DSTOCK_COUNT'], 'ubsan': ['-DSTOCK_COUNT', '-fsanitize=undefined',
         '-fno-sanitize-recover=all'], 'asan': ['-DSTOCK_COUNT', '-fsanitize=address',
         '-fno-omit-frame-pointer'], 'time': []}
CC = ['gcc', '-std=gnu11', '-O2', '-pthread', '-Wall', '-Wextra', '-Werror',
      '-fno-strict-aliasing', '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_LOCK_VALIDATOR=1',
      '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-no-pie',
      '-iquote', 'kernel/src/memory', '-Ikernel/src', HOST, 'kernel/src/utils/bitmap.c',
      'kernel/src/core/lock_graph.c']
# Cases with a zero exit must still be refused by the independent access counts.
MUTANTS = {
    'short-live': ('pmem.c', 'valid && slot < g_frame_lane_limit;',
                   'valid && slot+1 < g_frame_lane_limit;', 65, 'frame-live'),
    'short-limit': ('pmem.c', 'g_frame_lane_limit = slot + 1;',
                    'g_frame_lane_limit = slot;', 33, 'high-water'),
    'narrow-traffic': ('heap_usage.h', 'slot < HOBBYOS_MAX_CPUS ? slot + 1 : 0;',
                       'slot < HOBBYOS_MAX_CPUS ? (uint8_t)(slot + 1) : 0;', 257, 'high-water'),
    'short-frames': ('pmem.c', 's < HOBBYOS_MAX_CPUS; ++s)\n        n += entry_count',
                     's+1 < HOBBYOS_MAX_CPUS; ++s)\n        n += entry_count', 2048, 'reads frame-census'),
    'short-objects': ('heap.c', 'valid && s < HOBBYOS_MAX_CPUS;',
                      'valid && s+1 < HOBBYOS_MAX_CPUS;', 2048, 'reads heap-census'),
}
# Constants are ABI checks against the actual C layout printed on each execution.
# Possible slots, lane, owner, domain, traffic, observation, topology, identity,
# raw CPUID, decoded topology, stack owner, owner count, validation graph, graph slice.
LAYOUT = (2048, 128, 128, 262272, 64, 128, 15008072, 16, 1060, 6248, 400, 9729, 10331736, 4980)
REPS = {'frame-local': 1024, 'object-local': 1024, 'frame-live': 64, 'heap-live': 128,
        'frame-miss': 16, 'frame-census': 16, 'heap-census': 4, 'frame-drain': 2, 'heap-drain': 1}
BATCHES = range(-2, 11)


def expected(n):
    # Atomic loads of frame keys, object keys, owner flags and traffic fields,
    # then successful backend lock acquisitions. No simultaneous writers.
    f, h = 8*LIMIT, 32*LIMIT
    return {'frame-local': (8, 0, 0, 0, 0), 'object-local': (0, 8, 0, 0, 0),
            'frame-live': (8*n, 0, n, 0, 1), 'heap-live': (0, 0, 0, 4*(n+1), 0),
            'frame-miss': (f, 0, 0, 0, 1), 'frame-census': (f, 0, LIMIT, 0, 1),
            'heap-census': (0, h, LIMIT, 0, 2), 'frame-drain': (f, 0, LIMIT, 0, LIMIT),
            'heap-drain': (0, h, LIMIT, 0, 4*LIMIT)}


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def refused(action, reason):
    try:
        action()
    except ValueError as error:
        check(str(error) == reason, f'wrong refusal {reason} vs {error}')
        return
    raise ValueError('unexpected acceptance '+reason)


def write(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True)+'\n')


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def verify_output(raw, n, host, timed=False, previous_wall=0):
    rows = raw.splitlines()
    check(len(rows) == 3+len(REPS)*(len(BATCHES) if timed else 1), 'row count')
    check(rows[0] == 'layout '+' '.join(map(str, LAYOUT)), 'layout')
    check(rows[1] == f'empty {n} {n} {n} {32*n-1} 2048 65536', 'empty')
    check(rows[-1] == f'done {n} {host}', 'completion')
    reads = expected(n)
    if not timed:
        for name, row in zip(REPS, rows[2:-1], strict=True):
            check(row == f'count {n} {name} '+' '.join(map(str, reads[name])), 'reads '+name)
        return {op: dict(zip(('frames', 'objects', 'owners', 'traffic', 'locks'), counts))
                for op, counts in reads.items()}

    wall, thread = ({op: [] for op in REPS} for _ in range(2))
    previous_cpu = 0
    it = iter(rows[2:-1])
    for batch in BATCHES:
        for i in range(len(REPS)):
            op = tuple(REPS)[(i+batch+2) % len(REPS)]
            reps = REPS[op]
            fields = next(it).split()
            check(len(fields) == 11 and fields[:7] == list(map(str, ['time', n, op, batch,
                  reps, reps*reads[op][-1], host])), 'batch identity')
            a, b, c, d = map(int, fields[7:])
            check(previous_wall < a < d and previous_cpu < b < c, 'timestamps')
            previous_wall, previous_cpu = d, c
            if batch >= 0:
                wall[op].append(d-a)
                thread[op].append(c-b)

    return previous_wall, (wall, thread)


def summarize(forward, reverse):
    def series(clock, op, reps):
        a, b = forward[clock][op], reverse[clock][op]
        pooled = a+b
        check(len(a) == len(b) == 11, 'rounds')
        stats = [min(pooled), median(pooled), max(pooled), median(a), median(b)]
        return dict(zip(('min', 'median', 'max', 'ascending', 'descending'),
                        [round(v/reps, 3) for v in stats]))
    return {op: {'reps': count, 'wall_ns': series(0, op, count),
                 'thread_ns': series(1, op, count)} for op, count in REPS.items()}


def elf(blob):
    """Read load segments and the linked symbol table without relying on host tools."""
    check(blob[:7] == b'\x7fELF\x02\x01\x01' and len(blob) >= 64, 'ELF64')
    _, kind, arch, version, entry, ph, sh, _, size, ps, pn, ss, sn, names = struct.unpack_from(
        '<16sHHIQQQIHHHHHH', blob)
    check((kind, arch, version, size, ps, ss) == (2, 62, 1, 64, 56, 64), 'x86-64 executable')
    check(ph+ps*pn <= len(blob) and sh+ss*sn <= len(blob) and names < sn, 'ELF tables')
    loads = []
    for i in range(pn):
        kind, flags, start, va, pa, files, mem, align = struct.unpack_from('<II6Q', blob, ph+i*ps)
        if kind != 1:
            continue
        check(0 < files <= mem and start+files <= len(blob) and align == 4096 and
              start % align == pa % align == va % align == 0 and
              (not loads or loads[-1]['pa']+loads[-1]['memory'] <= pa), 'LOAD bounds')
        loads.append(dict(flags=flags, va=va, pa=pa, memory=mem, file=files))
    check([seg['flags'] for seg in loads] == [5, 5, 4, 6] and entry == loads[0]['va'], 'LOAD roles')
    sections = [struct.unpack_from('<II4QII2Q', blob, sh+i*ss) for i in range(sn)]

    def string(section, offset):
        check(section < sn, 'table link')
        _, kind, _, _, base, length, *_ = sections[section]
        check(kind == 3 and base+length <= len(blob) and offset < length, 'string bounds')
        return blob[base+offset:blob.index(0, base+offset, base+length)].decode('ascii')

    sections_by_name = {string(names, s[0]): i for i, s in enumerate(sections)}
    check({'.bss', '.symtab'} <= sections_by_name.keys(), 'ELF symbols')
    bidx = sections_by_name['.bss']
    _, kind, flags, va, _, bss, *_ = sections[bidx]
    rw = loads[-1]
    check(kind == 8 and flags == 3 and rw['va']+rw['file'] <= va and
          va+bss == rw['va']+rw['memory'], 'BSS mapping')
    _, kind, _, _, start, length, strings, _, _, step = sections[sections_by_name['.symtab']]
    check(kind == 2 and step == 24 and length % step == 0 and start+length <= len(blob), 'symbols')
    objects = {}
    for offset in range(start, start+length, step):
        name, info, _, section, addr, amount = struct.unpack_from('<IBBHQQ', blob, offset)
        if section == bidx and info & 15 == 1 and amount:
            check(va <= addr < addr+amount <= va+bss, 'object range')
            objects.setdefault(string(strings, name), []).append((addr, amount))

    # Include only symbols whose CPU dimension is established by a declaration.
    # A stride at the current bound is not a prediction for a different build.
    _, lane, owner, domain, traffic, obs, topology, identity, raw, decoded, stack, slots, graph, row = LAYOUT
    banks = {}
    def add(name, stride=None, extra=0, total=None):
        check(len(objects.get(name, [])) == 1, 'unique '+name)
        address, actual = objects[name][0]
        if stride is None:
            stride = (actual-extra)//LIMIT
        check(stride > 0 and extra >= 0 and actual == LIMIT*stride+extra and
              (total is None or actual == total), 'size '+name)
        banks[name] = dict(address=address, bytes=actual, per_slot=stride, shared=extra)

    for name in ('g_frame_domain', 'g_object_domain'):
        add(name, owner, domain-LIMIT*owner)
    add('g_frame_lanes', lane)
    add('g_object_lanes', 4*lane)
    stock = sum(x['bytes'] for x in banks.values())
    add('g_heap_traffic', traffic, traffic)
    add('g_pmm_observations', 2*obs, obs)
    add('g_stack_owners', 4*stack, (slots-4*LIMIT)*stack)
    stride = identity+4+raw+decoded
    add('g_cpu_topology', stride, topology-stride*LIMIT)
    add('g_cpu_stats', 2112, 2112)
    for name in ('g_scheduler_cpus g_cpu_local g_timer_bases g_tsc_cpu g_source_cpu g_source_pages '
                 'g_cpus g_balance g_class_excluded g_cache_cpus g_timer_cal g_timer_state '
                 'g_lapic_quiescent g_timer_irqs g_local_events queue_nodes queues readers').split():
        add(name)
    if 'g_lock_graph' in objects:
        add('g_lock_graph', row, graph-row*LIMIT)
        add('g_lock_context', 168, 168)
    for name in ('g_send_cycles', 'g_mmio_trace_records', 'g_mmio_trace_slot_hints'):
        if name in objects:
            add(name)
    end = va
    for bank in sorted(banks.values(), key=lambda b: b['address']):
        check(bank['address'] >= end, 'bank alias')
        end = bank['address']+bank['bytes']
    fixed = sum(bank['bytes'] for bank in banks.values())
    return dict(sha256=hashlib.sha256(blob).hexdigest(), file_bytes=len(blob), loads=loads,
                load_memory=sum(seg['memory'] for seg in loads),
                physical_span=rw['pa']+rw['memory']-loads[0]['pa'], bss=bss, stock_bytes=stock,
                stock_per_slot=5*lane+2*owner, identified_bytes=fixed, other_bss=bss-fixed,
                identified_per_slot=sum(b['per_slot'] for b in banks.values()), banks=banks)


def reader_controls(blob, counts, timings, host):
    controls = {}
    def reject(label, action, reason):
        refused(action, reason)
        controls[label] = reason
    reject('wrong-class', lambda: elf(blob[:4]+b'\x01'+blob[5:]), 'ELF64')
    reject('wrong-arch', lambda: elf(blob[:18]+b'\x03'+blob[19:]), 'x86-64 executable')
    reject('truncated', lambda: elf(blob[:64]), 'ELF tables')
    # Shorten an actual lane symbol by one slot, leaving the machine type intact.
    damaged = bytearray(blob)
    address = elf(blob)['banks']['g_frame_lanes']['address']
    field = struct.pack('<QQ', address, 128*LIMIT)
    check(blob.count(field) == 1, 'symbol control anchor')
    struct.pack_into('<Q', damaged, blob.index(field)+8, 128*(LIMIT-1))
    reject('short-bank', lambda: elf(damaged), 'size g_frame_lanes')

    def edit(label, raw, line, field, value, reason):
        rows = raw.splitlines()
        values = rows[line].split()
        values[field] = str(value)
        rows[line] = ' '.join(values)
        reject(label, lambda: verify_output('\n'.join(rows), 2048, host, raw is timings), reason)
    edit('short-image', counts, 0, 1, 32, 'layout')
    edit('stale-limit', counts, 1, 2, 2047, 'empty')
    edit('wrapped-index', counts, 1, 4, 0, 'empty')
    edit('missing-frame', counts, 4, 3, 16383, 'reads frame-live')
    edit('extra-lock', counts, 5, 7, 1, 'reads heap-live')
    edit('migration', timings, 20, 6, host+1, 'batch identity')
    edit('warmup-credit', timings, 2, 3, 0, 'batch identity')
    edit('short-batch', timings, 20, 4, 1, 'batch identity')
    edit('clock-reversal', timings, 20, 9, 0, 'timestamps')
    end, _ = verify_output(timings, LIMIT, host, True)
    reject('reused-run', lambda: verify_output(timings, LIMIT, host, True, end), 'timestamps')
    reject('lost-row', lambda: verify_output(counts.split('\n', 1)[1], 2048, host), 'row count')
    return controls


def mutation(label):
    name, old, new, _, _ = MUTANTS[label]
    source = (ROOT/MEM/name).read_text()
    check(source.count(old) == 1, 'mutation anchor '+label)
    source = source.replace(old, new)
    files = {name: source}
    if name == 'heap_usage.h':
        files['heap.c'] = (ROOT/MEM/'heap.c').read_text()
    return files


def sources(dependencies):
    paths = {Path(p) for p in dependencies.split() if p.endswith(('.h', '.c'))}
    paths = {(ROOT/p).resolve().relative_to(ROOT) for p in paths}
    check({Path(HOST), Path('scripts/per-cpu-allocator-host.c'), MEM/'heap.c', MEM/'heap_usage.h',
           MEM/'pmem.c', MEM/'allocator_cache.h', Path('kernel/src/smp/cpu_limits.h')} <= paths,
          'allocator dependencies')
    paths.add(Path(__file__).resolve().relative_to(ROOT))
    return {str(path): digest(ROOT/path) for path in sorted(paths)}


def commands(host):
    for mode, flags in MODES.items():
        yield mode+'-build', [*CC, *flags, '-o', '@/'+mode]
        for n in SLOTS:
            yield f'{mode}-{n}', ['@/'+mode, str(n), str(host)]
    # Mirror the warm and cold positions, using the exact same timed binary.
    for n in reversed(SLOTS):
        yield f'reverse-{n}', ['@/time', str(n), str(host)]
    for n in (0, LIMIT+1):
        yield 'outside-'+str(n), ['@/count', str(n), str(host)]
    for name, (_, _, _, n, _) in MUTANTS.items():
        yield name+'-build', [CC[0], '-I@/'+name+'-src', *CC[1:], '-DSTOCK_COUNT', '-o', '@/'+name]
        yield name, ['@/'+name, str(n), str(host)]


def replay(folder):
    metadata = json.loads((folder/'metadata.json').read_text())
    check(metadata['machine'] == 'x86_64' and metadata['compiler'] and metadata['model'], 'host')
    host = metadata['cpu']
    check(host in metadata['allowed'] and 0 <= host < 1024, 'affinity')
    check(metadata['sources'] == sources(metadata['dependencies']), 'source drift')
    blob = (folder/'kernel.elf').read_bytes()
    inventory = elf(blob)
    check(metadata['elf'] == inventory['sha256'], 'ELF identity')
    for name in MUTANTS:
        for file, source in mutation(name).items():
            check((folder/(name+'-src')/'memory'/file).read_text() == source, 'mutant source')
    matrix = {str(n): {} for n in SLOTS}
    previous_wall = 0
    ascending = {}
    controls = {}
    for label, command in commands(host):
        result = json.loads((folder/(label+'.json')).read_text())
        check(result['command'] == command, 'command '+label)
        raw, err = result['stdout'], result['stderr']
        if label.startswith('outside-') or (label in MUTANTS and
                                            not MUTANTS[label][-1].startswith('reads ')):
            reason = 'capacity' if label.startswith('outside-') else MUTANTS[label][-1]
            pre = '' if reason == 'capacity' else 'layout '+' '.join(map(str, LAYOUT))+'\n'
            check(result['status'] == 41 and err == 'REFUSED '+reason+'\n' and raw == pre,
                  'refusal '+label)
            controls[label] = reason
            continue
        check(not result['status'] and not err, 'execution '+label)
        if label.endswith('-build'):
            check(not raw and (folder/label[:-6]).stat().st_size, 'compile '+label)
        elif label in MUTANTS:
            n, reason = MUTANTS[label][-2:]
            refused(lambda: verify_output(raw, n, host), reason)
            controls[label] = reason
        else:
            mode, tag = label.split('-')
            if mode in ('time', 'reverse'):
                previous_wall, sample = verify_output(raw, int(tag), host, True, previous_wall)
                if mode == 'time':
                    ascending[tag] = sample
                else:
                    matrix[tag]['time'] = summarize(ascending[tag], sample)
            else:
                sample = verify_output(raw, int(tag), host)
                if mode == 'count':
                    matrix[tag]['counts'] = sample
                else:
                    check(sample == matrix[tag]['counts'], 'sanitizer counts')
    def output(mode):
        return json.loads((folder/f'{mode}-{LIMIT}.json').read_text())['stdout']
    controls.update(reader_controls(blob, output('count'), output('time'), host))
    inputs = {str(p.relative_to(folder)): digest(p) for p in sorted(folder.rglob('*'))
              if p.is_file() and p != folder/'receipt.json'}
    return dict(status='PASS', host_cpu=host, geometries=list(SLOTS), inventory=inventory,
                warmup_batches=4, measured_batches=22, executions=len(SLOTS)*(len(MODES)+1),
                controls=controls, results=matrix, inputs=inputs)


def run(folder, kernel):
    folder.mkdir(parents=True)
    check(folder != ROOT and kernel.is_file(), 'kernel path')
    shutil.copyfile(kernel, folder/'kernel.elf')
    inventory = elf((folder/'kernel.elf').read_bytes())
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    def query(args):
        return subprocess.check_output(args, cwd=ROOT, env=env, timeout=45, text=True)
    deps = query([*CC, '-DSTOCK_COUNT', '-MM', '-MT', 'unit'])
    allowed = sorted(os.sched_getaffinity(0))
    cpu = allowed[0]
    model = next(row.partition(':')[2].strip() for row in Path('/proc/cpuinfo').read_text().splitlines()
                 if row.startswith('model name'))
    write(folder/'metadata.json', dict(machine=os.uname().machine, release=os.uname().release,
          compiler=query(['gcc', '--version']), dependencies=deps, sources=sources(deps),
          cpu=cpu, allowed=allowed, model=model, elf=inventory['sha256']))
    for name in MUTANTS:
        target = folder/(name+'-src')/'memory'
        target.mkdir(parents=True)
        for file, source in mutation(name).items():
            (target/file).write_text(source)
    for label, command in commands(cpu):
        result = subprocess.run([s.replace('@/', str(folder)+'/') for s in command],
                                cwd=ROOT, env=env, capture_output=True, text=True, timeout=60)
        write(folder/(label+'.json'), dict(command=command, status=result.returncode,
              stdout=result.stdout, stderr=result.stderr))
        if result.returncode and not label.startswith('outside-') and label not in MUTANTS:
            raise ValueError(label+' '+result.stderr[-800:])
    result = replay(folder)
    write(folder/'receipt.json', result)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--output', type=Path)
    mode.add_argument('--replay', type=Path)
    parser.add_argument('--kernel', type=Path)
    args = parser.parse_args()
    if args.output:
        if not args.kernel:
            parser.error('--output requires --kernel')
        result = run(args.output.resolve(), args.kernel.resolve())
    else:
        folder = args.replay.resolve()
        result = replay(folder)
        check(result == json.loads((folder/'receipt.json').read_text()), 'receipt mismatch')
        if args.kernel:
            check(digest(args.kernel) == result['inventory']['sha256'], 'external ELF drift')
    print('STOCK_SCALING PASS', result['executions'], len(result['controls']),
          result['inventory']['sha256'])
